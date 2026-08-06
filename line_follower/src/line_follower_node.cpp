// red_line_follower_node.cpp
//
// Two-line red lane-keeping controller, ported from the Python prototype.
//
// IMPORTANT DESIGN POINT: the camera publishes at ~30Hz, but this node's
// control loop (PID compute + /cmd_vel publish) runs on its own 60Hz timer,
// decoupled from image arrival. The image callback only updates a small
// piece of shared state; the timer callback reads that state, runs the PID,
// and publishes Twist every tick.
//
// RUNTIME MODES (a std::atomic<RunMode>, flipped by four Empty/relay topics):
//   STOPPED   : publish NOTHING on cmd_vel (topic goes silent; the bridge
//               then hands control back to the physical RC).
//   FOLLOWING : normal lane-keeping, publishing cmd_vel at 60Hz.
//   APPROACHING : like FOLLOWING, but the lane-center TARGET is biased toward
//               the side the yellow line is on, for approach_duration_sec, to
//               drift the chassis away from the obstacle side before spinning.
//               When the timer expires it hands straight over to ROTATING.
//   ROTATING  : spin-in-place. We do NOT publish cmd_vel; instead we publish
//               a std_msgs/Bool = true on /bridge/rotate_in_place, which tells
//               the RC bridge to drive the steer channel to its rotate PWM.
//               The spin ends when the camera RE-ACQUIRES BOTH red lines after
//               first having lost them (that geometry only occurs at ~180°),
//               subject to a min-time floor and a max-time fail-safe. On
//               success we auto-switch to FOLLOWING; on timeout we HOLD
//               (STOPPED) and log an error rather than blindly driving.
//
// ── APPROACH-THEN-ROTATE (new) ────────────────────────────────────────────
// The 180° spin sweeps a radius. On one side of the lane there are cabins and
// glass doors; the other side is open floor marked by a YELLOW line (another
// vehicle's lane). Which PHYSICAL side is dangerous flips between mission
// legs, so we can't hardcode it -- but the yellow line always marks the SAFE
// side. So on the unloaded leg the mission node sends approach_then_rotate:
// the follower drives forward for approach_duration_sec while biasing its
// lane-center target toward whichever image side the yellow line is on, then
// spins. The yellow HSV mask is used ONLY to pick the bias SIGN (left/right),
// never to follow. If no yellow is seen, bias is zero (straight approach) and
// we log a warning.
//
// Topics:
//   in  image_topic          default: /camera/camera/color/image_raw
//   in  start_topic          default: /line_follower/start       (Empty -> FOLLOWING)
//   in  stop_topic           default: /line_follower/stop        (Empty -> STOPPED)
//   in  rotate_180_topic     default: /line_follower/rotate_180  (Empty -> ROTATING, then auto-FOLLOWING)
//   in  approach_rotate_topic default: /line_follower/approach_then_rotate (Empty -> APPROACHING -> ROTATING -> FOLLOWING)
//   out cmd_vel_topic        default: /cmd_vel
//   out rotate_in_place_topic default: /bridge/rotate_in_place   (Bool, true while spinning)
//   out debug_image           /line_follower/debug_image  (published at image rate)

#include <memory>
#include <mutex>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <limits>
#include <cmath>

#include "rclcpp/rclcpp.hpp"
#include "sensor_msgs/msg/image.hpp"
#include "geometry_msgs/msg/twist.hpp"
#include "std_msgs/msg/empty.hpp"
#include "std_msgs/msg/bool.hpp"
#include <opencv2/opencv.hpp>
#include <cstring>
#include <cstdio>

#ifdef HAVE_OPENCV_CUDA
#include <opencv2/cudaimgproc.hpp>
#include <opencv2/cudaarithm.hpp>
#include <opencv2/cudafilters.hpp>
#endif

using namespace std::chrono_literals;

// Manual ROS Image <-> cv::Mat conversion, deliberately NOT using cv_bridge.
// cv_bridge is a prebuilt binary linked against the system OpenCV (4.5.4 here),
// while this node links against a separately-built CUDA OpenCV (4.14 here).
static cv::Mat rosImageToMat(const sensor_msgs::msg::Image &msg)
{
  int cv_type;
  if (msg.encoding == "bgr8" || msg.encoding == "rgb8") cv_type = CV_8UC3;
  else if (msg.encoding == "mono8") cv_type = CV_8UC1;
  else if (msg.encoding == "16UC1") cv_type = CV_16UC1;
  else if (msg.encoding == "32FC1") cv_type = CV_32FC1;
  else throw std::runtime_error("rosImageToMat: unsupported encoding " + msg.encoding);

  cv::Mat wrapped(static_cast<int>(msg.height), static_cast<int>(msg.width), cv_type,
                  const_cast<uint8_t *>(msg.data.data()), msg.step);
  cv::Mat out = wrapped.clone();
  if (msg.encoding == "rgb8") {
    cv::cvtColor(out, out, cv::COLOR_RGB2BGR);
  }
  return out;
}

static sensor_msgs::msg::Image matToRosImage(const cv::Mat &mat, const std_msgs::msg::Header &header)
{
  sensor_msgs::msg::Image msg;
  msg.header = header;
  msg.height = mat.rows;
  msg.width = mat.cols;
  msg.encoding = "bgr8";
  msg.is_bigendian = false;
  msg.step = static_cast<uint32_t>(mat.cols * mat.elemSize());
  size_t size = static_cast<size_t>(msg.step) * mat.rows;
  msg.data.resize(size);
  if (mat.isContinuous()) {
    std::memcpy(msg.data.data(), mat.data, size);
  } else {
    for (int r = 0; r < mat.rows; ++r) {
      std::memcpy(msg.data.data() + r * msg.step, mat.ptr(r), msg.step);
    }
  }
  return msg;
}

class PID
{
public:
  PID(double kp, double ki, double kd, double out_limit)
  : kp_(kp), ki_(ki), kd_(kd), out_limit_(out_limit) {}

  void reset()
  {
    integral_ = 0.0;
    prev_error_ = 0.0;
  }

  double compute(double error, double dt)
  {
    if (dt <= 0.0) dt = 1e-3;
    integral_ += error * dt;
    integral_ = std::max(std::min(integral_, 1000.0), -1000.0);
    double derivative = (error - prev_error_) / dt;
    prev_error_ = error;
    double out = kp_ * error + ki_ * integral_ + kd_ * derivative;
    return std::max(std::min(out, out_limit_), -out_limit_);
  }

private:
  double kp_, ki_, kd_, out_limit_;
  double integral_ = 0.0;
  double prev_error_ = 0.0;
};

class RedLineFollowerNode : public rclcpp::Node
{
public:
  // STOPPED = hold + publish nothing; FOLLOWING = drive;
  // APPROACHING = drive with biased target; SETTLING = dead-stop pause before
  // the spin; ROTATING = spin in place.
  enum class RunMode { STOPPED, FOLLOWING, APPROACHING, SETTLING, ROTATING };

  RedLineFollowerNode() : Node("red_line_follower")
  {
    image_topic_ = declare_parameter<std::string>("image_topic", "/camera/camera/color/image_raw");
    cmd_vel_topic_ = declare_parameter<std::string>("cmd_vel_topic", "/cmd_vel");
    // Run-switch + rotation topics
    start_topic_ = declare_parameter<std::string>("start_topic", "/line_follower/start");
    stop_topic_  = declare_parameter<std::string>("stop_topic",  "/line_follower/stop");
    rotate_180_topic_ = declare_parameter<std::string>("rotate_180_topic", "/line_follower/rotate_180");
    approach_rotate_topic_ = declare_parameter<std::string>("approach_then_rotate_topic", "/line_follower/approach_then_rotate");
    rotate_in_place_topic_ = declare_parameter<std::string>("rotate_in_place_topic", "/bridge/rotate_in_place");

    linear_speed_ = declare_parameter<double>("linear_speed", 0.15);
    max_angular_z_ = declare_parameter<double>("max_angular_z", 1.0);
    roi_top_frac_ = declare_parameter<double>("roi_top_frac", 0.55);
    roi_bottom_frac_ = declare_parameter<double>("roi_bottom_frac", 1.0);
    min_contour_noise_area_ = declare_parameter<double>("min_contour_noise_area", 20.0);
    min_side_total_area_ = declare_parameter<double>("min_side_total_area", 150.0);
    min_span_frac_enter_ = declare_parameter<double>("min_span_frac_enter", 0.2);
    min_span_frac_exit_ = declare_parameter<double>("min_span_frac_exit", 0.12);
    split_estimate_alpha_ = declare_parameter<double>("split_estimate_alpha", 0.2);
    middle_exclude_frac_ = declare_parameter<double>("middle_exclude_frac", 0.5);
    min_line_aspect_ratio_ = declare_parameter<double>("min_line_aspect_ratio", 2.0);
    min_line_elongation_ = declare_parameter<double>("min_line_elongation", 2.5);
    lane_center_smoothing_alpha_ = declare_parameter<double>("lane_center_smoothing_alpha", 0.3);
    default_lane_width_px_ = declare_parameter<double>("default_lane_width_px", 400.0);
    lane_width_alpha_ = declare_parameter<double>("lane_width_alpha", 0.1);
    control_rate_hz_ = declare_parameter<double>("control_rate_hz", 60.0);
    lost_timeout_sec_ = declare_parameter<double>("lost_timeout_sec", 0.5);
    max_angular_step_ = declare_parameter<double>("max_angular_step", 0.03);

    // ---- Rotation (180° in place) tuning ----
    // Completion = lines lost for N frames, THEN both lines back for M frames,
    // AND at least rotation_min_sec elapsed. rotation_max_sec is the fail-safe.
    rotation_lost_frames_needed_      = declare_parameter<int>("rotation_lost_frames_needed", 3);      // consecutive no-line frames to confirm the start lines have left view
    rotation_reacquire_frames_needed_ = declare_parameter<int>("rotation_reacquire_frames_needed", 3);// consecutive BOTH-lines frames to confirm ~180° (single line at 90° never satisfies "both")
    rotation_min_sec_ = declare_parameter<double>("rotation_min_sec", 4.2);   // floor: ignore any re-acquire before this (tune to > ~110-120° at the bridge spin rate)
    rotation_max_sec_ = declare_parameter<double>("rotation_max_sec", 30.0);  // fail-safe: never spin longer than this

    // ---- Approach-then-rotate tuning ----
    approach_duration_sec_ = declare_parameter<double>("approach_duration_sec", 10.0); // how long to drive with the yellow-side bias before spinning
    approach_bias_px_      = declare_parameter<double>("approach_bias_px", 215.0);    // how many px to shift the lane-center TARGET toward the yellow side
    // After the approach ends, hold a dead stop for this long BEFORE spinning so
    // the chassis physically settles (no encoders, so this is a fixed timed halt,
    // not a measured one). Set 0 to spin immediately after approach.
    settle_before_rotate_sec_ = declare_parameter<double>("settle_before_rotate_sec", 1.5);
    // Yellow HSV bounds (single range; yellow doesn't wrap the hue circle like red).
    {
      auto ly = declare_parameter<std::vector<int64_t>>("lower_yellow", {18, 80, 80});
      auto uy = declare_parameter<std::vector<int64_t>>("upper_yellow", {35, 255, 255});
      lower_yellow_ = cv::Scalar(ly[0], ly[1], ly[2]);
      upper_yellow_ = cv::Scalar(uy[0], uy[1], uy[2]);
    }
    yellow_min_area_ = declare_parameter<double>("yellow_min_area", 200.0); // ignore yellow blobs smaller than this when deciding the side

    // ---- Collision avoidance (forward depth-band) tuning ----
    // Uses the raw depth image (16UC1, millimetres). We scan a horizontal band
    // in FRONT of the robot and stop forward motion if the closest VALID
    // reading is nearer than collision_stop_distance_m. Readings below the
    // sensor's ~0.4m minimum come back as 0 (invalid) and are IGNORED by
    // design (reflective floor makes an invalid-fraction guard unreliable here).
    collision_enabled_default_ = declare_parameter<bool>("collision_avoidance_enabled", true);
    depth_topic_ = declare_parameter<std::string>("depth_topic", "/camera/camera/depth/image_rect_raw");
    collision_enable_topic_ = declare_parameter<std::string>("collision_enable_topic", "/line_follower/collision_avoidance_enable");
    collision_stop_distance_m_ = declare_parameter<double>("collision_stop_distance_m", 0.5); // stop if closest valid reading is nearer than this
    depth_valid_min_m_ = declare_parameter<double>("depth_valid_min_m", 0.4);  // below this = sensor blind zone, treated as invalid (ignored)
    depth_valid_max_m_ = declare_parameter<double>("depth_valid_max_m", 6.0);  // above this = ignore (out of useful range / noise)
    // Forward danger band, as fractions of the depth image (0..1). Default: a
    // horizontal strip across the middle-lower part of the frame (robot-height
    // obstacles ahead), central 60% horizontally to avoid frame-edge noise.
    depth_band_top_frac_    = declare_parameter<double>("depth_band_top_frac", 0.40);
    depth_band_bottom_frac_ = declare_parameter<double>("depth_band_bottom_frac", 0.75);
    depth_band_left_frac_   = declare_parameter<double>("depth_band_left_frac", 0.20);
    depth_band_right_frac_  = declare_parameter<double>("depth_band_right_frac", 0.80);
    collision_min_valid_pixels_ = declare_parameter<int>("collision_min_valid_pixels", 25); // need at least this many close-valid px to trust a stop (rejects speckle)
    collision_enabled_.store(collision_enabled_default_);

    bool start_param = declare_parameter<bool>("start", false);
    run_mode_.store(start_param ? RunMode::FOLLOWING : RunMode::STOPPED);

    lane_width_estimate_px_ = default_lane_width_px_;

    double kp = declare_parameter<double>("kp", 0.006);
    double ki = declare_parameter<double>("ki", 0.0001);
    double kd = declare_parameter<double>("kd", 0.003);
    pid_ = std::make_unique<PID>(kp, ki, kd, max_angular_z_);

    {
      auto lr1 = declare_parameter<std::vector<int64_t>>("lower_red1", {0, 70, 50});
      auto ur1 = declare_parameter<std::vector<int64_t>>("upper_red1", {12, 255, 255});
      auto lr2 = declare_parameter<std::vector<int64_t>>("lower_red2", {168, 70, 50});
      auto ur2 = declare_parameter<std::vector<int64_t>>("upper_red2", {180, 255, 255});
      lower_red1_ = cv::Scalar(lr1[0], lr1[1], lr1[2]);
      upper_red1_ = cv::Scalar(ur1[0], ur1[1], ur1[2]);
      lower_red2_ = cv::Scalar(lr2[0], lr2[1], lr2[2]);
      upper_red2_ = cv::Scalar(ur2[0], ur2[1], ur2[2]);
    }
    morph_kernel_ = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5));

#ifdef HAVE_OPENCV_CUDA
    use_cuda_ = cv::cuda::getCudaEnabledDeviceCount() > 0;
    if (use_cuda_) {
      open_filter_ = cv::cuda::createMorphologyFilter(cv::MORPH_OPEN, CV_8UC1, morph_kernel_);
      close_filter_ = cv::cuda::createMorphologyFilter(cv::MORPH_CLOSE, CV_8UC1, morph_kernel_);
      RCLCPP_INFO(get_logger(), "CUDA device found -- red mask pipeline running on GPU.");
    } else {
      RCLCPP_WARN(get_logger(), "OpenCV built with CUDA support but no CUDA device detected -- using CPU mask pipeline.");
    }
#else
    use_cuda_ = false;
    RCLCPP_WARN(get_logger(), "OpenCV was built without CUDA support -- using CPU mask pipeline. "
                               "Rebuild with a CUDA-enabled OpenCV to run this on GPU.");
#endif

    cmd_pub_ = create_publisher<geometry_msgs::msg::Twist>(cmd_vel_topic_, 10);
    debug_pub_ = create_publisher<sensor_msgs::msg::Image>("/line_follower/debug_image", 10);
    rotate_pub_ = create_publisher<std_msgs::msg::Bool>(rotate_in_place_topic_, 10);

    image_sub_ = create_subscription<sensor_msgs::msg::Image>(
      image_topic_, rclcpp::SensorDataQoS(),
      std::bind(&RedLineFollowerNode::imageCb, this, std::placeholders::_1));

    start_sub_ = create_subscription<std_msgs::msg::Empty>(
      start_topic_, 10,
      [this](const std_msgs::msg::Empty::ConstSharedPtr) {
        RunMode old = run_mode_.exchange(RunMode::FOLLOWING);
        if (old != RunMode::FOLLOWING)
          RCLCPP_INFO(get_logger(), "Received on %s -- FOLLOWING.", start_topic_.c_str());
      });

    stop_sub_ = create_subscription<std_msgs::msg::Empty>(
      stop_topic_, 10,
      [this](const std_msgs::msg::Empty::ConstSharedPtr) {
        RunMode old = run_mode_.exchange(RunMode::STOPPED);
        if (old != RunMode::STOPPED)
          RCLCPP_INFO(get_logger(), "Received on %s -- STOPPED (silent cmd_vel).", stop_topic_.c_str());
      });

    rotate_sub_ = create_subscription<std_msgs::msg::Empty>(
      rotate_180_topic_, 10,
      [this](const std_msgs::msg::Empty::ConstSharedPtr) {
        // Request a rotate-then-follow leg. The control loop stamps the start
        // time; the epoch bump makes the image callback reset its counters.
        run_mode_.store(RunMode::ROTATING);
        rotate_epoch_.fetch_add(1);
        rotation_complete_.store(false);
        reset_smoothing_.store(true);
        rotate_init_needed_.store(true);
        RCLCPP_INFO(get_logger(), "Received on %s -- ROTATING in place, will auto-resume following once the lane is re-acquired.",
                    rotate_180_topic_.c_str());
      });

    approach_rotate_sub_ = create_subscription<std_msgs::msg::Empty>(
      approach_rotate_topic_, 10,
      [this](const std_msgs::msg::Empty::ConstSharedPtr) {
        // Request an approach-then-rotate leg: drive with a yellow-side bias
        // for approach_duration_sec, then spin. The control loop stamps the
        // approach start time.
        run_mode_.store(RunMode::APPROACHING);
        approach_init_needed_.store(true);
        reset_smoothing_.store(true);
        // Reset the per-approach yellow-side latch so a stale side can't carry over.
        approach_side_sign_.store(0);
        RCLCPP_INFO(get_logger(), "Received on %s -- APPROACHING (yellow-side bias) then rotating.",
                    approach_rotate_topic_.c_str());
      });

    // Collision avoidance: depth image (16UC1, mm) + a live enable/disable Bool.
    depth_sub_ = create_subscription<sensor_msgs::msg::Image>(
      depth_topic_, rclcpp::SensorDataQoS(),
      std::bind(&RedLineFollowerNode::depthCb, this, std::placeholders::_1));

    collision_enable_sub_ = create_subscription<std_msgs::msg::Bool>(
      collision_enable_topic_, 10,
      [this](const std_msgs::msg::Bool::ConstSharedPtr m) {
        bool old = collision_enabled_.exchange(m->data);
        if (old != m->data)
          RCLCPP_WARN(get_logger(), "Collision avoidance %s via %s.",
                      m->data ? "ENABLED" : "DISABLED", collision_enable_topic_.c_str());
      });

    last_control_time_ = now();
    rotation_start_time_ = now();
    approach_start_time_ = now();
    settle_start_time_ = now();
    auto period = std::chrono::duration<double>(1.0 / control_rate_hz_);
    control_timer_ = create_wall_timer(
      std::chrono::duration_cast<std::chrono::nanoseconds>(period),
      std::bind(&RedLineFollowerNode::controlLoop, this));

    RCLCPP_INFO(get_logger(),
      "red_line_follower (C++) started. control_rate=%.1fHz. "
      "start=%s stop=%s rotate_180=%s approach_then_rotate=%s -> rotate_flag=%s. "
      "approach_duration=%.1fs approach_bias=%.0fpx settle_before_rotate=%.1fs.",
      control_rate_hz_, start_topic_.c_str(), stop_topic_.c_str(),
      rotate_180_topic_.c_str(), approach_rotate_topic_.c_str(), rotate_in_place_topic_.c_str(),
      approach_duration_sec_, approach_bias_px_, settle_before_rotate_sec_);

    RCLCPP_INFO(get_logger(),
      "collision avoidance: default=%s topic=%s depth=%s stop=%.2fm band=[x %.2f-%.2f, y %.2f-%.2f] min_px=%d valid=[%.2f,%.2f]m.",
      collision_enabled_default_ ? "ON" : "OFF", collision_enable_topic_.c_str(), depth_topic_.c_str(),
      collision_stop_distance_m_, depth_band_left_frac_, depth_band_right_frac_,
      depth_band_top_frac_, depth_band_bottom_frac_, collision_min_valid_pixels_,
      depth_valid_min_m_, depth_valid_max_m_);
  }

private:
  cv::Mat getRedMask(const cv::Mat &roi)
  {
#ifdef HAVE_OPENCV_CUDA
    if (use_cuda_) {
      cv::cuda::GpuMat gpu_roi, gpu_hsv, gpu_mask1, gpu_mask2, gpu_mask, gpu_mask_open, gpu_mask_final;
      gpu_roi.upload(roi);
      cv::cuda::cvtColor(gpu_roi, gpu_hsv, cv::COLOR_BGR2HSV);
      cv::cuda::inRange(gpu_hsv, lower_red1_, upper_red1_, gpu_mask1);
      cv::cuda::inRange(gpu_hsv, lower_red2_, upper_red2_, gpu_mask2);
      cv::cuda::bitwise_or(gpu_mask1, gpu_mask2, gpu_mask);
      open_filter_->apply(gpu_mask, gpu_mask_open);
      close_filter_->apply(gpu_mask_open, gpu_mask_final);
      cv::Mat mask;
      gpu_mask_final.download(mask);
      return mask;
    }
#endif
    cv::Mat hsv, mask1, mask2, mask;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    cv::inRange(hsv, lower_red1_, upper_red1_, mask1);
    cv::inRange(hsv, lower_red2_, upper_red2_, mask2);
    cv::bitwise_or(mask1, mask2, mask);
    cv::morphologyEx(mask, mask, cv::MORPH_OPEN, morph_kernel_);
    cv::morphologyEx(mask, mask, cv::MORPH_CLOSE, morph_kernel_);
    return mask;
  }

  // Yellow mask (CPU only -- used rarely, only during APPROACHING to pick the
  // bias sign, so GPU is not worth the plumbing here).
  cv::Mat getYellowMask(const cv::Mat &roi)
  {
    cv::Mat hsv, mask;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    cv::inRange(hsv, lower_yellow_, upper_yellow_, mask);
    cv::morphologyEx(mask, mask, cv::MORPH_OPEN, morph_kernel_);
    cv::morphologyEx(mask, mask, cv::MORPH_CLOSE, morph_kernel_);
    return mask;
  }

  // Decide which image side the yellow line is on within the ROI.
  // Returns -1 (yellow on LEFT -> bias target left), +1 (yellow on RIGHT ->
  // bias target right), or 0 (no confident yellow -> no bias). The sign is the
  // direction we shift the lane-center TARGET, i.e. toward the yellow side.
  int yellowSideSign(const cv::Mat &roi, double image_center_x, double &yellow_cx_out, double &yellow_area_out)
  {
    cv::Mat ymask = getYellowMask(roi);
    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(ymask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    double weighted_x_sum = 0.0;
    double area_sum = 0.0;
    for (auto &c : contours) {
      double area = cv::contourArea(c);
      if (area < min_contour_noise_area_) continue;
      cv::Moments m = cv::moments(c);
      if (m.m00 < 1e-3) continue;
      double cx = m.m10 / m.m00;
      weighted_x_sum += cx * area;
      area_sum += area;
    }

    yellow_area_out = area_sum;
    if (area_sum < yellow_min_area_) {
      yellow_cx_out = -1.0;
      return 0; // not enough yellow to trust a side
    }
    double cx = weighted_x_sum / area_sum;
    yellow_cx_out = cx;
    return (cx < image_center_x) ? -1 : +1;
  }

  // ---- Depth callback: forward-band collision check (runs at depth rate) ----
  // 16UC1 image, values in millimetres, 0 = invalid. We scan the configured
  // forward band, keep only readings in [depth_valid_min_m, depth_valid_max_m]
  // (sub-0.4m blind-zone zeros are IGNORED by design), and record whether
  // enough close-valid pixels exist to call it an obstacle. The control loop
  // reads obstacle_blocked_ / obstacle_min_dist_m_ and freezes forward motion.
  void depthCb(const sensor_msgs::msg::Image::ConstSharedPtr &msg)
  {
    // Only meaningful for the two forward-driving modes; skip work otherwise.
    RunMode mode = run_mode_.load();
    const bool driving = (mode == RunMode::FOLLOWING || mode == RunMode::APPROACHING);
    if (!collision_enabled_.load() || !driving) {
      obstacle_blocked_.store(false);
      obstacle_min_dist_m_.store(-1.0);
      return;
    }

    if (msg->encoding != "16UC1") {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
        "Depth encoding %s unexpected (want 16UC1) -- collision check skipped.", msg->encoding.c_str());
      return;
    }

    const int W = static_cast<int>(msg->width);
    const int H = static_cast<int>(msg->height);
    if (W <= 0 || H <= 0) return;

    int x0 = std::clamp(static_cast<int>(depth_band_left_frac_   * W), 0, W - 1);
    int x1 = std::clamp(static_cast<int>(depth_band_right_frac_  * W), 0, W);
    int y0 = std::clamp(static_cast<int>(depth_band_top_frac_    * H), 0, H - 1);
    int y1 = std::clamp(static_cast<int>(depth_band_bottom_frac_ * H), 0, H);
    if (x1 <= x0 || y1 <= y0) return;

    const uint16_t min_mm = static_cast<uint16_t>(depth_valid_min_m_ * 1000.0);
    const uint16_t max_mm = static_cast<uint16_t>(depth_valid_max_m_ * 1000.0);
    const uint16_t stop_mm = static_cast<uint16_t>(collision_stop_distance_m_ * 1000.0);

    const uint8_t *base = msg->data.data();
    const size_t step = msg->step; // bytes per row

    uint16_t nearest_mm = std::numeric_limits<uint16_t>::max();
    int close_valid_px = 0; // valid readings strictly nearer than the stop distance

    for (int y = y0; y < y1; ++y) {
      const uint16_t *row = reinterpret_cast<const uint16_t *>(base + static_cast<size_t>(y) * step);
      for (int x = x0; x < x1; ++x) {
        uint16_t d = row[x];
        if (d < min_mm || d > max_mm) continue; // invalid / out of useful range (incl. sub-0.4m zeros)
        if (d < nearest_mm) nearest_mm = d;
        if (d < stop_mm) ++close_valid_px;
      }
    }

    const bool blocked = (close_valid_px >= collision_min_valid_pixels_);
    obstacle_blocked_.store(blocked);
    obstacle_min_dist_m_.store(
      nearest_mm == std::numeric_limits<uint16_t>::max() ? -1.0 : nearest_mm / 1000.0);

    if (blocked) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 1000,
        "[collision] obstacle at %.2fm (%d px < %.2fm) -- freezing forward motion.",
        nearest_mm / 1000.0, close_valid_px, collision_stop_distance_m_);
    }
  }

  double aspectRatio(const std::vector<cv::Point> &contour)
  {
    cv::RotatedRect rect = cv::minAreaRect(contour);
    double w = std::max(static_cast<double>(rect.size.width), 1.0);
    double h = std::max(static_cast<double>(rect.size.height), 1.0);
    return std::max(w, h) / std::min(w, h);
  }

  double elongation(const std::vector<cv::Point> &contour)
  {
    double area = cv::contourArea(contour);
    if (area < 1e-3) return 0.0;
    double perim = cv::arcLength(contour, true);
    return (perim * perim) / (4.0 * CV_PI * area);
  }

  void publishRotateFlag(bool v)
  {
    std_msgs::msg::Bool m;
    m.data = v;
    rotate_pub_->publish(m);
  }

  // Shared rotate-setup: used by the rotate_180 topic callback, the approach
  // path (after SETTLING), and the no-settle approach path. Sets ROTATING and
  // primes all the completion-detection state exactly the same way.
  void beginRotation()
  {
    run_mode_.store(RunMode::ROTATING);
    rotate_epoch_.fetch_add(1);
    rotation_complete_.store(false);
    reset_smoothing_.store(true);
    rotate_init_needed_.store(true);
  }

  // ---- Vision callback: runs at camera rate (~30Hz), updates shared state ----
  void imageCb(const sensor_msgs::msg::Image::ConstSharedPtr &msg)
  {
    // Reset the lane-center/split smoothing when the control loop asks (e.g. a
    // fresh rotation) so a stale pre-rotation estimate can't jerk the resume.
    if (reset_smoothing_.exchange(false)) {
      smoothed_lane_center_x_ = -1.0;
      split_x_estimate_ = -1.0;
    }

    cv::Mat frame;
    try {
      frame = rosImageToMat(*msg);
    } catch (const std::exception &e) {
      RCLCPP_ERROR(get_logger(), "Image conversion error: %s", e.what());
      return;
    }
    int h = frame.rows, w = frame.cols;
    double image_center_x = w / 2.0;

    int top = static_cast<int>(h * roi_top_frac_);
    int bottom = static_cast<int>(h * roi_bottom_frac_);
    cv::Rect roi_rect(0, top, w, bottom - top);
    cv::Mat roi = frame(roi_rect);

    cv::Mat mask = getRedMask(roi);

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(mask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    double split_x = (split_x_estimate_ >= 0.0) ? split_x_estimate_ : image_center_x;

    double dead_zone_half = middle_exclude_frac_ * (lane_width_estimate_px_ / 2.0);
    double left_boundary = split_x - dead_zone_half;
    double right_boundary = split_x + dead_zone_half;

    struct SideAgg {
      double weighted_x_sum = 0.0;
      double area_sum = 0.0;
      int min_x = std::numeric_limits<int>::max();
      int max_x = std::numeric_limits<int>::min();
      int min_y = std::numeric_limits<int>::max();
      int max_y = std::numeric_limits<int>::min();
    };
    SideAgg left, right;

    std::vector<std::vector<cv::Point>> qualifying_contours;

    for (auto &c : contours) {
      double area = cv::contourArea(c);
      if (area < min_contour_noise_area_) continue;
      if (aspectRatio(c) < min_line_aspect_ratio_ && elongation(c) < min_line_elongation_) continue;
      cv::Moments m = cv::moments(c);
      if (m.m00 < 1e-3) continue;
      double cx = m.m10 / m.m00;
      cv::Rect bbox = cv::boundingRect(c);

      SideAgg *side = nullptr;
      if (cx <= left_boundary) side = &left;
      else if (cx >= right_boundary) side = &right;
      else continue;

      side->weighted_x_sum += cx * area;
      side->area_sum += area;
      side->min_x = std::min(side->min_x, bbox.x);
      side->max_x = std::max(side->max_x, bbox.x + bbox.width);
      side->min_y = std::min(side->min_y, bbox.y);
      side->max_y = std::max(side->max_y, bbox.y + bbox.height);
      qualifying_contours.push_back(c);
    }

    double roi_height = static_cast<double>(roi_rect.height);
    double roi_diag = std::sqrt(static_cast<double>(roi_rect.width) * roi_rect.width
      + roi_height * roi_height);
    double left_diag = (left.area_sum > 0.0)
      ? std::sqrt(std::pow(static_cast<double>(left.max_x - left.min_x), 2)
                 + std::pow(static_cast<double>(left.max_y - left.min_y), 2))
      : 0.0;
    double right_diag = (right.area_sum > 0.0)
      ? std::sqrt(std::pow(static_cast<double>(right.max_x - right.min_x), 2)
                 + std::pow(static_cast<double>(right.max_y - right.min_y), 2))
      : 0.0;
    double enter_threshold = min_span_frac_enter_ * roi_diag;
    double exit_threshold = min_span_frac_exit_ * roi_diag;

    if (left_side_valid_) {
      if (left.area_sum < min_side_total_area_ || left_diag < exit_threshold) left_side_valid_ = false;
    } else {
      if (left.area_sum >= min_side_total_area_ && left_diag >= enter_threshold) left_side_valid_ = true;
    }
    if (right_side_valid_) {
      if (right.area_sum < min_side_total_area_ || right_diag < exit_threshold) right_side_valid_ = false;
    } else {
      if (right.area_sum >= min_side_total_area_ && right_diag >= enter_threshold) right_side_valid_ = true;
    }
    bool left_ok = left_side_valid_;
    bool right_ok = right_side_valid_;

    double left_cx = left_ok ? left.weighted_x_sum / left.area_sum : -1.0;
    double right_cx = right_ok ? right.weighted_x_sum / right.area_sum : -1.0;

    double lane_center_x = -1.0;
    bool valid = false;

    if (left_ok && right_ok) {
      double measured_width = right_cx - left_cx;
      bool width_plausible = measured_width > 50.0
        && measured_width > 0.5 * lane_width_estimate_px_
        && measured_width < 2.0 * lane_width_estimate_px_;
      if (width_plausible) {
        lane_width_estimate_px_ = lane_width_alpha_ * measured_width
          + (1.0 - lane_width_alpha_) * lane_width_estimate_px_;
      }
      lane_center_x = (left_cx + right_cx) / 2.0;
      valid = true;
    } else if (left_ok) {
      lane_center_x = left_cx + lane_width_estimate_px_ / 2.0;
      valid = true;
    } else if (right_ok) {
      lane_center_x = right_cx - lane_width_estimate_px_ / 2.0;
      valid = true;
    }

    if (valid) {
      lane_center_x = (smoothed_lane_center_x_ >= 0.0)
        ? lane_center_smoothing_alpha_ * lane_center_x + (1.0 - lane_center_smoothing_alpha_) * smoothed_lane_center_x_
        : lane_center_x;
      smoothed_lane_center_x_ = lane_center_x;

      double new_split = lane_center_x;
      split_x_estimate_ = (split_x_estimate_ >= 0.0)
        ? split_estimate_alpha_ * new_split + (1.0 - split_estimate_alpha_) * split_x_estimate_
        : new_split;
    }

    // ── Yellow-side bias (only while APPROACHING) ──────────────────────────
    // Pick the sign once per approach (latch the first confident reading), then
    // shift the target we hand to the control loop toward the yellow side. The
    // TRUE (unbiased) lane center is still what feeds split/width smoothing
    // above, so following geometry is untouched; we only move the setpoint.
    double target_center_x = lane_center_x;
    bool approach_now = (run_mode_.load() == RunMode::APPROACHING);
    double yellow_cx = -1.0, yellow_area = 0.0;
    int yellow_side = 0;
    if (approach_now) {
      yellow_side = yellowSideSign(roi, image_center_x, yellow_cx, yellow_area);
      int latched = approach_side_sign_.load();
      if (latched == 0 && yellow_side != 0) {
        approach_side_sign_.store(yellow_side);
        latched = yellow_side;
        RCLCPP_INFO(get_logger(),
          "[approach] yellow line on %s (cx=%.0f, area=%.0f) -- biasing target %s by %.0fpx.",
          yellow_side < 0 ? "LEFT" : "RIGHT", yellow_cx, yellow_area,
          yellow_side < 0 ? "left" : "right", approach_bias_px_);
      }
      if (valid && latched != 0) {
        target_center_x = lane_center_x + latched * approach_bias_px_;
      }
    }

    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      detection_valid_ = valid;
      if (valid) {
        image_center_x_ = image_center_x;
        lane_center_x_ = lane_center_x;   // true center (for logging/diag)
        target_center_x_ = target_center_x; // possibly biased setpoint the PID chases
        last_detection_time_ = now();
      }
    }

    // ---- Rotation completion tracking (only while ROTATING) ----
    // Phase 1 (rot_lines_lost_ == false): wait until the START lines have left
    // view for rotation_lost_frames_needed consecutive frames.
    // Phase 2: after that, wait for BOTH lines to be simultaneously valid for
    // rotation_reacquire_frames_needed consecutive frames. Requiring BOTH is
    // the key rejection of the 90° case, where only one line is ever visible.
    if (run_mode_.load() == RunMode::ROTATING) {
      int ep = rotate_epoch_.load();
      if (ep != rot_seen_epoch_) {          // a new rotation started -> reset counters
        rot_seen_epoch_ = ep;
        rot_lost_frames_ = 0;
        rot_reacq_frames_ = 0;
        rot_lines_lost_ = false;
      }
      const bool both = left_ok && right_ok;
      const bool any  = valid;
      if (!rot_lines_lost_) {
        if (!any) {
          if (++rot_lost_frames_ >= rotation_lost_frames_needed_) {
            rot_lines_lost_ = true;
            rot_reacq_frames_ = 0;
            RCLCPP_INFO(get_logger(), "[rotate] start lines lost -- now watching for both lines to re-appear.");
          }
        } else {
          rot_lost_frames_ = 0;
        }
      } else {
        if (both) {
          if (++rot_reacq_frames_ >= rotation_reacquire_frames_needed_) {
            rotation_complete_.store(true);
          }
        } else {
          rot_reacq_frames_ = 0;
        }
      }
    } else {
      rot_seen_epoch_ = -1; // ensure the next rotation re-initializes cleanly
    }

    // Debug image (published at camera rate)
    cv::Mat debug = roi.clone();
    cv::drawContours(debug, qualifying_contours, -1, cv::Scalar(0, 255, 0), cv::FILLED);
    if (valid) {
      cv::circle(debug, cv::Point(static_cast<int>(lane_center_x), roi.rows / 2), 8, cv::Scalar(255, 255, 255), -1);
    }
    if (approach_now) {
      // Show the biased setpoint (magenta) and yellow centroid (yellow) too.
      if (valid) {
        cv::circle(debug, cv::Point(static_cast<int>(target_center_x), roi.rows / 2), 8, cv::Scalar(255, 0, 255), -1);
      }
      if (yellow_cx >= 0.0) {
        cv::line(debug, cv::Point(static_cast<int>(yellow_cx), 0),
                 cv::Point(static_cast<int>(yellow_cx), roi.rows), cv::Scalar(0, 255, 255), 2);
      }
    }
    {
      char buf[160];
      std::snprintf(buf, sizeof(buf), "L area=%.0f/%.0f diag=%.0f enter=%.0f exit=%.0f ok=%d",
        left.area_sum, min_side_total_area_, left_diag, enter_threshold, exit_threshold, left_ok ? 1 : 0);
      cv::putText(debug, buf, cv::Point(10, 20), cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(0, 255, 255), 1);
      std::snprintf(buf, sizeof(buf), "R area=%.0f/%.0f diag=%.0f enter=%.0f exit=%.0f ok=%d",
        right.area_sum, min_side_total_area_, right_diag, enter_threshold, exit_threshold, right_ok ? 1 : 0);
      cv::putText(debug, buf, cv::Point(10, 40), cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(0, 255, 255), 1);
      if (approach_now) {
        int latched = approach_side_sign_.load();
        std::snprintf(buf, sizeof(buf), "APPROACH bias=%s (%.0fpx) yellow_area=%.0f",
          latched < 0 ? "LEFT" : (latched > 0 ? "RIGHT" : "none"), approach_bias_px_, yellow_area);
        cv::putText(debug, buf, cv::Point(10, 60), cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(255, 0, 255), 1);
      }
    }
    auto debug_msg = matToRosImage(debug, msg->header);
    debug_pub_->publish(debug_msg);
  }

  // ---- Control loop: fixed 60Hz, independent of camera rate ----
  void controlLoop()
  {
    rclcpp::Time now_time = now();
    double dt = (now_time - last_control_time_).seconds();
    last_control_time_ = now_time;

    // A fresh rotation request: stamp the spin start time.
    if (rotate_init_needed_.exchange(false)) {
      rotation_start_time_ = now_time;
      RCLCPP_INFO(get_logger(),
        "Rotate-in-place started -- spinning until lane re-acquired (min %.1fs, max %.1fs).",
        rotation_min_sec_, rotation_max_sec_);
    }

    // A fresh approach request: stamp the approach start time and reset the PID
    // so the biased setpoint doesn't inherit stale integral.
    if (approach_init_needed_.exchange(false)) {
      approach_start_time_ = now_time;
      pid_->reset();
      last_angular_z_ = 0.0;
      have_had_detection_ = false; // require a fresh detection for the approach
      RCLCPP_INFO(get_logger(),
        "Approach started -- driving with yellow-side bias for %.1fs, then rotating.",
        approach_duration_sec_);
    }

    RunMode mode = run_mode_.load();

    // If we left ROTATING by any path (e.g. a stop mid-spin), make sure the
    // bridge's rotate flag is cleared exactly once.
    if (prev_mode_ == RunMode::ROTATING && mode != RunMode::ROTATING) {
      publishRotateFlag(false);
    }
    prev_mode_ = mode;

    // ── ROTATING ──────────────────────────────────────────────────────────
    if (mode == RunMode::ROTATING) {
      const double elapsed = (now_time - rotation_start_time_).seconds();
      const bool done = rotation_complete_.load() && elapsed >= rotation_min_sec_;
      const bool timed_out = elapsed >= rotation_max_sec_;

      if (done || timed_out) {
        publishRotateFlag(false);           // stop the bridge spin immediately
        pid_->reset();
        last_angular_z_ = 0.0;
        reset_smoothing_.store(true);       // start following from a fresh estimate
        if (done) {
          run_mode_.store(RunMode::FOLLOWING);
          RCLCPP_INFO(get_logger(),
            "Rotation complete in %.1fs -- lane re-acquired, resuming FOLLOWING.", elapsed);
        } else {
          run_mode_.store(RunMode::STOPPED);
          RCLCPP_ERROR(get_logger(),
            "Rotation did not re-acquire the lane within %.1fs -- HOLDING. Manual recovery needed.",
            rotation_max_sec_);
        }
        prev_mode_ = run_mode_.load();
        return;
      }

      publishRotateFlag(true);   // keep spinning; bridge drives steer to rotate_pwm
      // Deliberately NO cmd_vel while rotating.
      return;
    }

    // ── STOPPED ───────────────────────────────────────────────────────────
    if (mode == RunMode::STOPPED) {
      pid_->reset();
      last_angular_z_ = 0.0;
      return; // publish NOTHING on cmd_vel -> bridge hands back to physical RC
    }

    // ── APPROACHING transition check ───────────────────────────────────────
    // When the approach timer expires, DON'T spin immediately. First enter
    // SETTLING: publish a dead stop for settle_before_rotate_sec so the chassis
    // physically halts, then hand over to ROTATING. No re-centering step -- we
    // spin from wherever the biased approach left us.
    if (mode == RunMode::APPROACHING) {
      // If collision avoidance has us blocked, PAUSE the approach timer: shove
      // the start time forward by this tick's dt so `elapsed` doesn't advance
      // while we're stopped. This guarantees the full biased travel resumes
      // once the obstacle clears, rather than spinning short.
      const bool blocked_now = collision_enabled_.load() && obstacle_blocked_.load();
      if (blocked_now) {
        approach_start_time_ = approach_start_time_ + rclcpp::Duration::from_seconds(dt);
      }
      const double elapsed = (now_time - approach_start_time_).seconds();
      if (elapsed >= approach_duration_sec_) {
        if (settle_before_rotate_sec_ > 0.0) {
          RCLCPP_INFO(get_logger(),
            "Approach complete (%.1fs) -- SETTLING (dead stop %.1fs) before rotating.",
            elapsed, settle_before_rotate_sec_);
          run_mode_.store(RunMode::SETTLING);
          settle_start_time_ = now_time;
          pid_->reset();
          last_angular_z_ = 0.0;
          prev_mode_ = RunMode::SETTLING;
          geometry_msgs::msg::Twist twist; // stop this tick
          twist.linear.x = 0.0;
          twist.angular.z = 0.0;
          cmd_pub_->publish(twist);
          return;
        }
        // settle disabled -> go straight to ROTATING
        RCLCPP_INFO(get_logger(),
          "Approach complete (%.1fs) -- transitioning to ROTATING (no settle).", elapsed);
        beginRotation();
        prev_mode_ = RunMode::ROTATING;
        geometry_msgs::msg::Twist twist;
        twist.linear.x = 0.0;
        twist.angular.z = 0.0;
        cmd_pub_->publish(twist);
        return;
      }
      // else: fall through to the FOLLOWING/APPROACHING drive block below,
      // which reads target_center_x_ (already biased in the image callback).
    }

    // ── SETTLING ───────────────────────────────────────────────────────────
    // Dead stop before the spin. Keep publishing zero cmd_vel (so the bridge
    // holds neutral rather than releasing to RC) until the settle time elapses,
    // then start the rotation via the shared setup path.
    if (mode == RunMode::SETTLING) {
      const double elapsed = (now_time - settle_start_time_).seconds();
      if (elapsed >= settle_before_rotate_sec_) {
        RCLCPP_INFO(get_logger(),
          "Settle complete (%.1fs) -- robot stopped, transitioning to ROTATING.", elapsed);
        beginRotation();
        prev_mode_ = RunMode::ROTATING;
        return;
      }
      geometry_msgs::msg::Twist twist; // hold dead stop
      twist.linear.x = 0.0;
      twist.angular.z = 0.0;
      cmd_pub_->publish(twist);
      return;
    }

    // ── FOLLOWING / APPROACHING drive ──────────────────────────────────────
    double target_center_x, image_center_x, lane_center_x;
    bool valid;
    rclcpp::Time last_detection_time;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      lane_center_x = lane_center_x_;
      target_center_x = target_center_x_;
      image_center_x = image_center_x_;
      valid = detection_valid_;
      last_detection_time = last_detection_time_;
    }

    double since_detection = have_had_detection_ ? (now_time - last_detection_time).seconds() : 1e9;
    if (valid) have_had_detection_ = true;

    geometry_msgs::msg::Twist twist;

    if (since_detection <= lost_timeout_sec_ && have_had_detection_) {
      // Chase the (possibly biased) target. In FOLLOWING, target == true center.
      double error = target_center_x - image_center_x;
      double angular_z = -pid_->compute(error, dt);

      double delta = angular_z - last_angular_z_;
      if (delta > max_angular_step_) angular_z = last_angular_z_ + max_angular_step_;
      else if (delta < -max_angular_step_) angular_z = last_angular_z_ - max_angular_step_;
      last_angular_z_ = angular_z;

      twist.linear.x = linear_speed_;
      twist.angular.z = angular_z;
      lost_log_counter_ = 0;
      if ((++diag_log_counter_ % static_cast<int>(control_rate_hz_) * 1) == 1) {
        RCLCPP_INFO(get_logger(), "%serror=%.1fpx (target=%.1f true_center=%.1f image_center=%.1f) angular_z=%.4f",
          mode == RunMode::APPROACHING ? "[approach] " : "",
          error, target_center_x, lane_center_x, image_center_x, angular_z);
      }
    } else {
      pid_->reset();
      last_angular_z_ = 0.0;
      twist.linear.x = 0.0;
      twist.angular.z = 0.0;
      if (have_had_detection_ && (++lost_log_counter_ % (static_cast<int>(control_rate_hz_) * 1) == 1)) {
        RCLCPP_WARN(get_logger(), "Lane lost (no valid detection within %.2fs) — holding.", lost_timeout_sec_);
      }
    }

    // ── Collision freeze ───────────────────────────────────────────────────
    // If an obstacle is within stop distance, zero the FORWARD velocity but
    // keep the angular command so the robot stays lined up on the lane while it
    // waits. Auto-resumes the instant the band clears (depthCb flips the flag).
    if (collision_enabled_.load() && obstacle_blocked_.load()) {
      twist.linear.x = 0.0;
      if ((++collision_log_counter_ % static_cast<int>(control_rate_hz_)) == 1) {
        double d = obstacle_min_dist_m_.load();
        RCLCPP_WARN(get_logger(),
          "%sforward motion frozen -- obstacle at %.2fm (holding, steering still active).",
          mode == RunMode::APPROACHING ? "[approach] " : "", d);
      }
    } else {
      collision_log_counter_ = 0;
    }

    cmd_pub_->publish(twist);
  }

  // Params
  std::string image_topic_, cmd_vel_topic_;
  std::string start_topic_, stop_topic_, rotate_180_topic_, approach_rotate_topic_, rotate_in_place_topic_;
  double linear_speed_, max_angular_z_, roi_top_frac_, roi_bottom_frac_;
  double default_lane_width_px_, lane_width_alpha_, lane_width_estimate_px_;
  double min_contour_noise_area_, min_side_total_area_, min_span_frac_enter_, min_span_frac_exit_, split_estimate_alpha_;
  double middle_exclude_frac_, min_line_aspect_ratio_, min_line_elongation_;
  double lane_center_smoothing_alpha_;
  double smoothed_lane_center_x_ = -1.0;
  double split_x_estimate_ = -1.0;
  bool left_side_valid_ = false;
  bool right_side_valid_ = false;
  double control_rate_hz_, lost_timeout_sec_, max_angular_step_;

  // Rotation params
  int rotation_lost_frames_needed_, rotation_reacquire_frames_needed_;
  double rotation_min_sec_, rotation_max_sec_;

  // Approach params
  double approach_duration_sec_, approach_bias_px_, yellow_min_area_;
  double settle_before_rotate_sec_;

  // Collision-avoidance params
  bool collision_enabled_default_;
  std::string depth_topic_, collision_enable_topic_;
  double collision_stop_distance_m_, depth_valid_min_m_, depth_valid_max_m_;
  double depth_band_top_frac_, depth_band_bottom_frac_, depth_band_left_frac_, depth_band_right_frac_;
  int collision_min_valid_pixels_;

  cv::Scalar lower_red1_, upper_red1_, lower_red2_, upper_red2_;
  cv::Scalar lower_yellow_, upper_yellow_;
  cv::Mat morph_kernel_;
  bool use_cuda_ = false;
#ifdef HAVE_OPENCV_CUDA
  cv::Ptr<cv::cuda::Filter> open_filter_;
  cv::Ptr<cv::cuda::Filter> close_filter_;
#endif

  std::unique_ptr<PID> pid_;

  // Run mode + rotation control (atomics: written by sub callbacks, read by loops)
  std::atomic<RunMode> run_mode_{RunMode::STOPPED};
  std::atomic<bool> rotate_init_needed_{false};
  std::atomic<bool> rotation_complete_{false};
  std::atomic<int>  rotate_epoch_{0};
  std::atomic<bool> reset_smoothing_{false};
  // Approach control
  std::atomic<bool> approach_init_needed_{false};
  std::atomic<int>  approach_side_sign_{0}; // -1 left, +1 right, 0 not yet latched
  // Collision-avoidance shared state (written by depthCb, read by control loop)
  std::atomic<bool>   collision_enabled_{true};
  std::atomic<bool>   obstacle_blocked_{false};
  std::atomic<double> obstacle_min_dist_m_{-1.0};
  int collision_log_counter_ = 0;
  RunMode prev_mode_ = RunMode::STOPPED;
  rclcpp::Time rotation_start_time_;
  rclcpp::Time approach_start_time_;
  rclcpp::Time settle_start_time_;

  // Rotation frame counters -- touched ONLY in the image callback
  int rot_lost_frames_ = 0;
  int rot_reacq_frames_ = 0;
  bool rot_lines_lost_ = false;
  int rot_seen_epoch_ = -1;

  // Shared state between vision callback and control timer
  std::mutex state_mutex_;
  double lane_center_x_ = -1.0;      // true (unbiased) center
  double target_center_x_ = -1.0;    // biased setpoint the PID chases (== center in FOLLOWING)
  double image_center_x_ = 0.0;
  bool detection_valid_ = false;
  rclcpp::Time last_detection_time_;
  bool have_had_detection_ = false;
  int lost_log_counter_ = 0;
  int diag_log_counter_ = 0;
  double last_angular_z_ = 0.0;

  rclcpp::Time last_control_time_;

  rclcpp::Publisher<geometry_msgs::msg::Twist>::SharedPtr cmd_pub_;
  rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr debug_pub_;
  rclcpp::Publisher<std_msgs::msg::Bool>::SharedPtr rotate_pub_;
  rclcpp::Subscription<sensor_msgs::msg::Image>::SharedPtr image_sub_;
  rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr start_sub_;
  rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr stop_sub_;
  rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr rotate_sub_;
  rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr approach_rotate_sub_;
  rclcpp::Subscription<sensor_msgs::msg::Image>::SharedPtr depth_sub_;
  rclcpp::Subscription<std_msgs::msg::Bool>::SharedPtr collision_enable_sub_;
  rclcpp::TimerBase::SharedPtr control_timer_;
};

int main(int argc, char **argv)
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<RedLineFollowerNode>());
  rclcpp::shutdown();
  return 0;
}