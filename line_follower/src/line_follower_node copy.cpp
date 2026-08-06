// red_line_follower_node.cpp
//
// Two-line red lane-keeping controller, ported from the Python prototype.
//
// IMPORTANT DESIGN POINT: the camera publishes at ~30Hz, but this node's
// control loop (PID compute + /cmd_vel publish) runs on its own 60Hz timer,
// decoupled from image arrival. The image callback only updates a small
// piece of shared state (the latest lane_center_x + whether a detection is
// currently valid); the timer callback reads that state, runs the PID, and
// publishes Twist every tick -- so /cmd_vel is published at a steady 60Hz
// even though the vision measurement underlying it only updates every other
// tick on average. This matters if your flight controller / mavros setup
// expects a consistent high-rate command stream rather than one gated by
// camera FPS.
//
// RUNTIME ENABLE/DISABLE: two std_msgs/Empty topics act as a soft run switch.
// Publishing on start_topic enables driving; publishing on stop_topic disables
// it WITHOUT killing the node -- while disabled the control loop still ticks
// at 60Hz and publishes a zero Twist (so the downstream command-rate stays
// steady), it just doesn't drive. A later start resumes immediately from the
// current detection state (no forced re-acquisition). The subscription
// callbacks only flip an atomic flag; all controller-touching logic stays in
// the control loop, so this is race-free even under a multi-threaded executor.
//
// Topics:
//   in  image_topic    default: /camera/camera/color/image_raw
//   in  start_topic    default: /line_follower/start   (std_msgs/Empty -- enable driving)
//   in  stop_topic     default: /line_follower/stop    (std_msgs/Empty -- hold zero cmd_vel)
//   out cmd_vel_topic  default: /cmd_vel
//   out debug_image     /line_follower/debug_image  (published at image rate, for rqt_image_view)
//
// Params mirror the Python node: roi_top_frac, roi_bottom_frac, kp/ki/kd,
// linear_speed, max_angular_z, min_line_area, default_lane_width_px,
// lane_width_alpha, start (safety switch, default false).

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
#include "std_msgs/msg/empty.hpp"          // [START/STOP] run-switch messages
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
// Passing a cv::Mat constructed by one build's allocator into functions compiled
// against the other is an ABI hazard (undefined behavior) -- doing the byte copy
// ourselves means we never construct a Mat using any 4.5.4-compiled code.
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
  cv::Mat out = wrapped.clone(); // copy out of the message's buffer before it's freed/reused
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
  RedLineFollowerNode() : Node("red_line_follower")
  {
    image_topic_ = declare_parameter<std::string>("image_topic", "/camera/camera/color/image_raw");
    cmd_vel_topic_ = declare_parameter<std::string>("cmd_vel_topic", "/cmd_vel");
    // [START/STOP] topic names for the runtime run-switch
    start_topic_ = declare_parameter<std::string>("start_topic", "/line_follower/start");
    stop_topic_  = declare_parameter<std::string>("stop_topic",  "/line_follower/stop");

    linear_speed_ = declare_parameter<double>("linear_speed", 0.15);
    max_angular_z_ = declare_parameter<double>("max_angular_z", 1.0);
    roi_top_frac_ = declare_parameter<double>("roi_top_frac", 0.55);
    roi_bottom_frac_ = declare_parameter<double>("roi_bottom_frac", 1.0);
    min_contour_noise_area_ = declare_parameter<double>("min_contour_noise_area", 20.0);   // pure speckle filter only
    min_side_total_area_ = declare_parameter<double>("min_side_total_area", 150.0);        // aggregate area required per side
    min_span_frac_enter_ = declare_parameter<double>("min_span_frac_enter", 0.2);  // side must clear THIS fraction of ROI diagonal to become valid (measured turn geometry: 230-262 px against a ~1320px diagonal, i.e. ~0.17-0.20 -- set with margin above that)
    min_span_frac_exit_ = declare_parameter<double>("min_span_frac_exit", 0.12);   // once valid, must drop below THIS (lower) fraction to become invalid again -- this gap is what prevents flicker right at one threshold
    split_estimate_alpha_ = declare_parameter<double>("split_estimate_alpha", 0.2);        // smoothing for the left/right split boundary
    middle_exclude_frac_ = declare_parameter<double>("middle_exclude_frac", 0.5);          // fraction of half-lane-width to exclude around the split (rejects center-painted icons/marks)
    min_line_aspect_ratio_ = declare_parameter<double>("min_line_aspect_ratio", 2.0);      // reject blob-shaped contours (icons/symbols) regardless of position -- real line dashes are elongated even when short
    min_line_elongation_ = declare_parameter<double>("min_line_elongation", 2.5);          // perimeter^2/(4*pi*area) -- curvature-independent elongation check. A contour passes if EITHER this OR aspect-ratio clears its threshold, since a curved arc can have a near-square bounding box (failing aspect ratio) despite clearly being a long thin line (perimeter-based check catches this).
    lane_center_smoothing_alpha_ = declare_parameter<double>("lane_center_smoothing_alpha", 0.3); // EMA on the reported lane center itself
    default_lane_width_px_ = declare_parameter<double>("default_lane_width_px", 400.0);
    lane_width_alpha_ = declare_parameter<double>("lane_width_alpha", 0.1);
    control_rate_hz_ = declare_parameter<double>("control_rate_hz", 60.0);
    lost_timeout_sec_ = declare_parameter<double>("lost_timeout_sec", 0.5); // stop if no fresh detection this long
    max_angular_step_ = declare_parameter<double>("max_angular_step", 0.03); // max change in angular_z per control tick (rad/s) -- hard bound on oscillation regardless of upstream noise

    // [START/STOP] Seed the run-state from the existing `start` param: start:=true
    // keeps today's launch behavior (drives once a lane is seen), start:=false
    // waits for a message on start_topic. Either way the topics override live.
    running_.store(declare_parameter<bool>("start", false));

    lane_width_estimate_px_ = default_lane_width_px_;

    double kp = declare_parameter<double>("kp", 0.006);
    double ki = declare_parameter<double>("ki", 0.0001);
    double kd = declare_parameter<double>("kd", 0.003);
    pid_ = std::make_unique<PID>(kp, ki, kd, max_angular_z_);

    {
      // HSV thresholds for red, as live-tunable parameters. S and V floors are
      // deliberately broad (not tightly fit to one lighting condition) --
      // hue barely changes with lighting for a given paint color, but S/V
      // drop substantially in dimmer conditions (e.g. no headlight vs
      // headlight on), and a narrow S/V floor throws away real red pixels
      // that just happen to be less brightly lit, not actually a different
      // color. Widen these params live if a specific lighting condition
      // still under-detects: `ros2 param set /red_line_follower lower_red1 "[0,60,40]"`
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

    image_sub_ = create_subscription<sensor_msgs::msg::Image>(
      image_topic_, rclcpp::SensorDataQoS(),
      std::bind(&RedLineFollowerNode::imageCb, this, std::placeholders::_1));

    // [START/STOP] Run-switch subscriptions. Callbacks only flip the atomic flag;
    // they log only on an actual state transition (exchange() returns the prior
    // value) so repeated messages don't spam the log.
    start_sub_ = create_subscription<std_msgs::msg::Empty>(
      start_topic_, 10,
      [this](const std_msgs::msg::Empty::ConstSharedPtr) {
        if (!running_.exchange(true))
          RCLCPP_INFO(get_logger(), "Received on %s -- line following ENABLED.", start_topic_.c_str());
      });

    stop_sub_ = create_subscription<std_msgs::msg::Empty>(
      stop_topic_, 10,
      [this](const std_msgs::msg::Empty::ConstSharedPtr) {
        if (running_.exchange(false))
          RCLCPP_INFO(get_logger(), "Received on %s -- line following DISABLED (holding zero cmd_vel).", stop_topic_.c_str());
      });

    last_control_time_ = now();
    auto period = std::chrono::duration<double>(1.0 / control_rate_hz_);
    control_timer_ = create_wall_timer(
      std::chrono::duration_cast<std::chrono::nanoseconds>(period),
      std::bind(&RedLineFollowerNode::controlLoop, this));

    RCLCPP_INFO(get_logger(),
      "red_line_follower (C++) started. image_topic=%s cmd_vel_topic=%s control_rate=%.1fHz. "
      "Publish std_msgs/Empty on %s to enable, %s to hold (node stays alive).",
      image_topic_.c_str(), cmd_vel_topic_.c_str(), control_rate_hz_,
      start_topic_.c_str(), stop_topic_.c_str());
  }

private:
  // Builds the red HSV mask. Runs on GPU via OpenCV's CUDA module when available
  // (cvtColor + inRange + morphology all execute on-device); otherwise falls back
  // to the equivalent CPU calls. Contour extraction is NOT done here -- OpenCV's
  // CUDA module has no GPU contour-finding primitive, so the caller always runs
  // cv::findContours on CPU against the (already much smaller) binary mask
  // returned by this function.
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
    // CPU fallback
    cv::Mat hsv, mask1, mask2, mask;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    cv::inRange(hsv, lower_red1_, upper_red1_, mask1);
    cv::inRange(hsv, lower_red2_, upper_red2_, mask2);
    cv::bitwise_or(mask1, mask2, mask);
    cv::morphologyEx(mask, mask, cv::MORPH_OPEN, morph_kernel_);
    cv::morphologyEx(mask, mask, cv::MORPH_CLOSE, morph_kernel_);
    return mask;
  }

  // Aspect ratio of a contour's minimum-area bounding rectangle. Real lane
  // lines -- continuous or a single short dash -- are narrow strips, so this
  // stays well above 1.0 even for a small dash. A painted icon/symbol is a
  // blob with comparable width and height, so this sits close to 1.0
  // regardless of its total area or where it happens to be positioned.
  double aspectRatio(const std::vector<cv::Point> &contour)
  {
    cv::RotatedRect rect = cv::minAreaRect(contour);
    double w = std::max(static_cast<double>(rect.size.width), 1.0);
    double h = std::max(static_cast<double>(rect.size.height), 1.0);
    return std::max(w, h) / std::min(w, h);
  }

  // Isoperimetric ratio: perimeter^2 / (4*pi*area). A circle scores 1.0
  // (minimum possible); any long thin shape scores much higher, and unlike
  // aspectRatio() above, this does NOT assume the shape is straight -- it's
  // based on total path length, so a curved arc that bends back within its
  // own straight bounding box (defeating aspectRatio) still scores high here.
  double elongation(const std::vector<cv::Point> &contour)
  {
    double area = cv::contourArea(contour);
    if (area < 1e-3) return 0.0;
    double perim = cv::arcLength(contour, true);
    return (perim * perim) / (4.0 * CV_PI * area);
  }

  // ---- Vision callback: runs at camera rate (~30Hz), only updates shared state ----
  void imageCb(const sensor_msgs::msg::Image::ConstSharedPtr &msg)
  {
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

    // Classify each contour as belonging to the left or right lane line using
    // an adaptively-tracked split boundary (defaults to image center, then
    // follows wherever the lane actually sits frame to frame). Contours on
    // each side are aggregated together -- this treats a continuous line and
    // a line broken into many dashes identically, since aggregation doesn't
    // care how many disconnected pieces make up a side.
    double split_x = (split_x_estimate_ >= 0.0) ? split_x_estimate_ : image_center_x;

    // Anything painted between the two lane lines (floor icons, symbols, arrows)
    // sits close to the split boundary, while the real lines sit out near
    // +/- half the lane width from it. Excluding a dead-zone around the split
    // -- rather than classifying every contour into whichever side it's
    // nominally closer to -- keeps center-painted marks from ever being
    // counted as part of either line, regardless of which side they'd fall on.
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

    std::vector<std::vector<cv::Point>> qualifying_contours; // for debug visualization only

    for (auto &c : contours) {
      double area = cv::contourArea(c);
      if (area < min_contour_noise_area_) continue; // filter pure speckle noise only, not shape-based
      if (aspectRatio(c) < min_line_aspect_ratio_ && elongation(c) < min_line_elongation_) continue; // reject blob-shaped icons/marks -- passes if EITHER metric says "this is a thin line", straight or curved
      cv::Moments m = cv::moments(c);
      if (m.m00 < 1e-3) continue;
      double cx = m.m10 / m.m00;
      cv::Rect bbox = cv::boundingRect(c);

      SideAgg *side = nullptr;
      if (cx <= left_boundary) side = &left;
      else if (cx >= right_boundary) side = &right;
      else continue; // inside the dead-zone -- ignore entirely, neither side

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
    // A real lane line -- straight, dashed, OR curving through a turn -- spans
    // a large fraction of the ROI's diagonal extent, regardless of whether
    // that extent runs vertically (straightaway), horizontally (sharp turn),
    // or diagonally (moderate curve). A compact blob (floor icon, debris, a
    // glare spot) does not span much of the diagonal in ANY orientation.
    // Using the diagonal instead of vertical-only span is what lets a turning
    // lane -- where the visible line becomes mostly horizontal -- still be
    // recognized as a line instead of being rejected like an icon.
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

    // Hysteresis, not a single threshold: once a side is considered valid, it
    // takes dropping below the LOWER exit_threshold to become invalid again --
    // not just dipping slightly below whatever got it validated in the first
    // place. This is what actually stops the centroid from flickering in and
    // out frame to frame when the measurement sits close to one boundary.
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
      // Sanity-bound the width update: an outlier "both sides" frame (e.g. a
      // misclassified contour) must not be allowed to corrupt the running
      // width estimate, since single-side inference depends on it staying
      // accurate -- a bad width here causes sustained biased error on every
      // subsequent single-side-only frame, not just a one-off glitch.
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
      // Smooth the reported lane center itself -- this is what actually feeds
      // the PID. Without this, a single frame's mode switch (both-sides <->
      // single-side inference) can jump the raw estimate discontinuously,
      // producing exactly the sharp angular.z chatter seen on the bench.
      lane_center_x = (smoothed_lane_center_x_ >= 0.0)
        ? lane_center_smoothing_alpha_ * lane_center_x + (1.0 - lane_center_smoothing_alpha_) * smoothed_lane_center_x_
        : lane_center_x;
      smoothed_lane_center_x_ = lane_center_x;

      // Smoothly track the left/right split boundary so classification adapts
      // as the robot drifts or the lane curves, instead of being pinned to a
      // fixed image-center split forever.
      double new_split = lane_center_x;
      split_x_estimate_ = (split_x_estimate_ >= 0.0)
        ? split_estimate_alpha_ * new_split + (1.0 - split_estimate_alpha_) * split_x_estimate_
        : new_split;
    }

    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      detection_valid_ = valid;
      if (valid) {
        image_center_x_ = image_center_x;
        lane_center_x_ = lane_center_x;
        last_detection_time_ = now();
      }
    }

    // Debug image (published at camera rate, not tied to the 60Hz control loop)
    // Only qualifying contours are tinted -- this reflects exactly what the
    // algorithm is actually using, so rejected icons/marks visibly stay their
    // original color instead of misleadingly showing green.
    cv::Mat debug = roi.clone();
    cv::drawContours(debug, qualifying_contours, -1, cv::Scalar(0, 255, 0), cv::FILLED);
    if (valid) {
      cv::circle(debug, cv::Point(static_cast<int>(lane_center_x), roi.rows / 2), 8, cv::Scalar(255, 255, 255), -1);
    }

    // Diagnostic overlay: shows exactly why left/right passed or failed
    // validity, since a contour showing green (passed per-contour filters)
    // doesn't guarantee the aggregated side passes the area/span check --
    // this makes that failure visible instead of requiring guesswork.
    {
      char buf[160];
      std::snprintf(buf, sizeof(buf), "L area=%.0f/%.0f diag=%.0f enter=%.0f exit=%.0f ok=%d",
        left.area_sum, min_side_total_area_, left_diag, enter_threshold, exit_threshold, left_ok ? 1 : 0);
      cv::putText(debug, buf, cv::Point(10, 20), cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(0, 255, 255), 1);
      std::snprintf(buf, sizeof(buf), "R area=%.0f/%.0f diag=%.0f enter=%.0f exit=%.0f ok=%d",
        right.area_sum, min_side_total_area_, right_diag, enter_threshold, exit_threshold, right_ok ? 1 : 0);
      cv::putText(debug, buf, cv::Point(10, 40), cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(0, 255, 255), 1);
    }
    auto debug_msg = matToRosImage(debug, msg->header);
    debug_pub_->publish(debug_msg);
  }

  // ---- Control loop: runs on a fixed 60Hz timer, independent of camera rate ----
  void controlLoop()
  {
    rclcpp::Time now_time = now();
    double dt = (now_time - last_control_time_).seconds();
    last_control_time_ = now_time;

    // [START/STOP] Soft run-switch gate. When disabled we publish NOTHING at all
    // on cmd_vel -- the loop still ticks but returns before any publish, so the
    // topic goes silent rather than emitting a stream of zeros. Resetting the PID
    // and the slew reference every disabled tick means a later start resumes from
    // a clean integrator with no windup accumulated over the idle period, ramping
    // cleanly from zero -- while the detection state is left untouched, so driving
    // resumes immediately if the lane is still visible.
    //
    // NOTE: whatever consumes cmd_vel is now responsible for its own timeout/
    // failsafe when the stream stops (e.g. mavros/base holding or stopping on
    // command loss), since this node no longer sends an explicit zero on stop.
    if (!running_.load()) {
      pid_->reset();
      last_angular_z_ = 0.0;
      return;
    }

    double lane_center_x, image_center_x;
    bool valid;
    rclcpp::Time last_detection_time;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      lane_center_x = lane_center_x_;
      image_center_x = image_center_x_;
      valid = detection_valid_;
      last_detection_time = last_detection_time_;
    }

    double since_detection = have_had_detection_ ? (now_time - last_detection_time).seconds() : 1e9;
    if (valid) have_had_detection_ = true;

    geometry_msgs::msg::Twist twist;

    if (since_detection <= lost_timeout_sec_ && have_had_detection_) {
      double error = lane_center_x - image_center_x;
      double angular_z = -pid_->compute(error, dt);

      // Slew-rate limit: no matter how noisy the upstream measurement is, the
      // output cannot change by more than max_angular_step_ in a single tick.
      // This is what actually guarantees smooth, non-oscillating commands --
      // smoothing the measurement reduces jumps, this bounds them outright.
      double delta = angular_z - last_angular_z_;
      if (delta > max_angular_step_) angular_z = last_angular_z_ + max_angular_step_;
      else if (delta < -max_angular_step_) angular_z = last_angular_z_ - max_angular_step_;
      last_angular_z_ = angular_z;

      // [START/STOP] Driving is gated by running_ (checked and returned above),
      // so no per-tick `start` param read is needed here anymore.
      twist.linear.x = linear_speed_;
      twist.angular.z = angular_z;
      lost_log_counter_ = 0;
      if ((++diag_log_counter_ % static_cast<int>(control_rate_hz_) * 1) == 1) {
        RCLCPP_INFO(get_logger(), "error=%.1fpx (lane_center=%.1f image_center=%.1f) angular_z=%.4f",
          error, lane_center_x, image_center_x, angular_z);
      }
    } else {
      pid_->reset();
      last_angular_z_ = 0.0; // reset the slew-limiter's reference point too, so a resume ramps cleanly from zero
      twist.linear.x = 0.0;
      twist.angular.z = 0.0;
      if (have_had_detection_ && (++lost_log_counter_ % (static_cast<int>(control_rate_hz_) * 1) == 1)) {
        RCLCPP_WARN(get_logger(), "Lane lost (no valid detection within %.2fs) — holding.", lost_timeout_sec_);
      }
    }

    cmd_pub_->publish(twist);
  }

  // Params
  std::string image_topic_, cmd_vel_topic_;
  std::string start_topic_, stop_topic_;  // [START/STOP]
  double linear_speed_, max_angular_z_, roi_top_frac_, roi_bottom_frac_;
  double default_lane_width_px_, lane_width_alpha_, lane_width_estimate_px_;
  double min_contour_noise_area_, min_side_total_area_, min_span_frac_enter_, min_span_frac_exit_, split_estimate_alpha_;
  double middle_exclude_frac_, min_line_aspect_ratio_, min_line_elongation_;
  double lane_center_smoothing_alpha_;
  double smoothed_lane_center_x_ = -1.0; // -1 = no smoothed value yet
  double split_x_estimate_ = -1.0; // -1 = not yet established, falls back to image center
  bool left_side_valid_ = false;  // persistent hysteresis state, survives across frames
  bool right_side_valid_ = false;
  double control_rate_hz_, lost_timeout_sec_, max_angular_step_;
  cv::Scalar lower_red1_, upper_red1_, lower_red2_, upper_red2_;
  cv::Mat morph_kernel_;
  bool use_cuda_ = false;
#ifdef HAVE_OPENCV_CUDA
  cv::Ptr<cv::cuda::Filter> open_filter_;
  cv::Ptr<cv::cuda::Filter> close_filter_;
#endif

  std::unique_ptr<PID> pid_;

  // [START/STOP] Runtime run-switch. Written only by the two Empty-topic callbacks,
  // read only by the control loop; atomic so it stays correct under any executor.
  std::atomic<bool> running_{false};

  // Shared state between vision callback and control timer
  std::mutex state_mutex_;
  double lane_center_x_ = -1.0;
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
  rclcpp::Subscription<sensor_msgs::msg::Image>::SharedPtr image_sub_;
  rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr start_sub_;  // [START/STOP]
  rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr stop_sub_;   // [START/STOP]
  rclcpp::TimerBase::SharedPtr control_timer_;
};

int main(int argc, char **argv)
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<RedLineFollowerNode>());
  rclcpp::shutdown();
  return 0;
}