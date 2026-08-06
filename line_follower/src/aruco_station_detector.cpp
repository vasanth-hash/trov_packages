// aruco_station_detector.cpp
// Detects ArUco markers (DICT_4X4_50) from the RealSense color stream and, on
// top of that, runs the delivery mission state machine that drives the red
// line-follower node. It speaks the *delivery_runner* topic language so the
// existing UI keeps working unchanged (delivery_runner itself is retired).
//
// MISSION FLOW
//   1. UI publishes /delivery/go (std_msgs/String) with a station NAME.
//   2. We map name -> marker ID, start the follower, state=OUTBOUND.
//   3. Drive watching ONLY the target ID. After min_confirm_frames CONSECUTIVE
//      sightings the target is "armed".
//   4. Once armed, when the target has been out of view for target_lost_timeout_sec,
//      it's ARRIVED: stop the follower (robot halts by the marker), state=ARRIVED,
//      wait for /delivery/unloaded.
//   5. UI publishes /delivery/unloaded -> return leg, target becomes Store (ID 3),
//      state=RETURNING. Same arm-then-out-of-view logic -> stop, state=IDLE.
//
// ── PRE-LEG WAIT (new) ────────────────────────────────────────────────────
// On both /delivery/go and /delivery/unloaded, we do NOT fire the follower
// immediately. We first wait pre_leg_wait_sec (default 5s) so the operator can
// step clear of the UGV and open up space. During the wait the follower gets
// no start/rotate signal, so it stays idle and the bridge holds neutral /
// releases to the physical RC. When the timer elapses we fire the appropriate
// follower signal and the leg begins. A single one-shot wall timer is used;
// only one leg can be pending at a time (state gating already guarantees this).
//
// ── ROTATE-IN-PLACE START ─────────────────────────────────────────────────
// The robot can only translate forward; to head back down the line after a
// delivery it must first spin 180°. The line follower owns the actual spin +
// vision-based completion; THIS node only decides WHETHER a leg should begin
// with a rotation, and fires the right topic:
//     approach-then-rotate -> /line_follower/approach_then_rotate (Empty):
//                    follower first drives with a yellow-side bias for a few
//                    seconds (to clear the obstacle side), THEN spins, THEN
//                    auto-resumes following. Used for the UNLOADED (return) leg.
//     plain rotate -> /line_follower/rotate_180 (Empty): follower spins, then
//                    auto-resumes following. Used for the outbound leg.
//     plain start  -> /line_follower/start (Empty): follower drives immediately.
//
// WHICH LEGS ROTATE
//   * /delivery/unloaded : ALWAYS rotates (gated only by rotate_on_unloaded),
//     and uses the APPROACH-THEN-ROTATE variant so the chassis first drifts to
//     the safe (yellow) side before spinning.
//   * /delivery/go       : rotates only if rotate_on_go AND store_seen_count > 0,
//     and uses the PLAIN rotate variant.
//     Rationale: the robot starts parked at the store FACING OUT toward the
//     lane, so the very first go needs no turn. After one full round trip it
//     ends parked facing TOWARD the store, so every subsequent go must flip
//     first. store_seen_count increments each time a RETURNING leg reaches the
//     store. initial_store_seen lets you preset it (e.g. set 1 on a restart
//     when the robot is already sitting in the post-return, facing-store pose).
//
// Both rotations are individually disableable via rotate_on_go /
// rotate_on_unloaded, in which case you rotate the robot by hand.
//
// NOTE: cv_bridge is deliberately NOT used (system OpenCV 4.5.4 vs custom 4.14
// ABI hazard). Image <-> cv::Mat conversion is done manually.
//
// Works with both OpenCV APIs:
//   - OpenCV <= 4.6  -> cv::aruco::detectMarkers
//   - OpenCV >= 4.7  -> cv::aruco::ArucoDetector

#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/image.hpp>
#include <std_msgs/msg/string.hpp>
#include <std_msgs/msg/empty.hpp>
#include <opencv2/opencv.hpp>
#include <opencv2/aruco.hpp>

#include <cstring>
#include <map>
#include <string>
#include <vector>

class ArucoStationDetector : public rclcpp::Node
{
public:
  ArucoStationDetector() : Node("aruco_station_detector")
  {
    // ---- Parameters ----
    image_topic_ = this->declare_parameter<std::string>(
        "image_topic", "/camera/camera/color/image_raw");
    publish_debug_image_ = this->declare_parameter<bool>("publish_debug_image", true);
    detection_cooldown_sec_ = this->declare_parameter<double>("detection_cooldown_sec", 2.0);

    // Mission tuning
    min_confirm_frames_ = this->declare_parameter<int>("min_confirm_frames", 5);
    target_lost_timeout_sec_ = this->declare_parameter<double>("target_lost_timeout_sec", 1.0);
    map_name_ = this->declare_parameter<std::string>("map_name", "unknown");

    // Pre-leg wait: seconds to hold before firing the follower on go/unloaded,
    // giving the operator time to clear the robot.
    pre_leg_wait_sec_ = this->declare_parameter<double>("pre_leg_wait_sec", 5.0);

    // Rotation control
    rotate_on_go_       = this->declare_parameter<bool>("rotate_on_go", true);        // master switch for the outbound flip (still also gated by the counter below)
    rotate_on_unloaded_ = this->declare_parameter<bool>("rotate_on_unloaded", true);  // master switch for the return flip (always applies when true)
    initial_store_seen_ = this->declare_parameter<int>("initial_store_seen", 0);      // preset store-visit count; set 1 on restart if the robot is already parked facing the store
    store_seen_count_   = initial_store_seen_;

    // Topic names
    line_start_topic_    = this->declare_parameter<std::string>("line_follower_start_topic", "/line_follower/start");
    line_stop_topic_     = this->declare_parameter<std::string>("line_follower_stop_topic",  "/line_follower/stop");
    line_rotate_topic_   = this->declare_parameter<std::string>("line_follower_rotate_topic","/line_follower/rotate_180");
    line_approach_rotate_topic_ = this->declare_parameter<std::string>("line_follower_approach_rotate_topic","/line_follower/approach_then_rotate");
    go_topic_            = this->declare_parameter<std::string>("go_topic",              "/delivery/go");
    unloaded_topic_      = this->declare_parameter<std::string>("unloaded_topic",        "/delivery/unloaded");
    status_topic_        = this->declare_parameter<std::string>("status_topic",          "/delivery/status");
    routes_topic_        = this->declare_parameter<std::string>("available_routes_topic","/delivery/available_routes");

    // ---- Marker ID -> Station name map ----
    // Names use spaces to match exactly what the UI publishes on /delivery/go.
    // (IDs 8 and 11 intentionally unused.)
    station_names_ = {
      {0,  "Room 3"},
      {1,  "Enclosure 6"},
      {2,  "Enclosure 9"},
      {3,  "Store"},
      {4,  "Station 1"},
      {5,  "Station 2"},
      {6,  "Room 4"},
      {7,  "Room 5"},
      {9,  "Enclosure 7"},
      {10, "Enclosure 8"},
      {12, "Room 10"},
      {13, "Room 11"},
    };

    store_id_ = 3;
    for (const auto & kv : station_names_) {
      name_to_id_[kv.second] = kv.first;
      if (kv.second == "Store") store_id_ = kv.first;
    }

    // ---- ArUco setup ----
#if CV_VERSION_MAJOR > 4 || (CV_VERSION_MAJOR == 4 && CV_VERSION_MINOR >= 7)
    dictionary_ = cv::aruco::getPredefinedDictionary(cv::aruco::DICT_4X4_50);
    detector_params_ = cv::aruco::DetectorParameters();
    detector_ = std::make_unique<cv::aruco::ArucoDetector>(dictionary_, detector_params_);
#else
    dictionary_ = cv::aruco::getPredefinedDictionary(cv::aruco::DICT_4X4_50);
    detector_params_ = cv::aruco::DetectorParameters::create();
#endif

    // ---- ROS interfaces ----
    image_sub_ = this->create_subscription<sensor_msgs::msg::Image>(
        image_topic_, rclcpp::SensorDataQoS(),
        std::bind(&ArucoStationDetector::imageCallback, this, std::placeholders::_1));

    station_pub_ = this->create_publisher<std_msgs::msg::String>("detected_station", 10);

    if (publish_debug_image_) {
      debug_image_pub_ = this->create_publisher<sensor_msgs::msg::Image>(
          "aruco_debug_image", rclcpp::SensorDataQoS());
    }

    // Line-follower control: start / stop / rotate_180 / approach_then_rotate (all Empty)
    line_start_pub_    = this->create_publisher<std_msgs::msg::Empty>(line_start_topic_, 10);
    line_stop_pub_     = this->create_publisher<std_msgs::msg::Empty>(line_stop_topic_, 10);
    line_rotate_pub_   = this->create_publisher<std_msgs::msg::Empty>(line_rotate_topic_, 10);
    line_approach_rotate_pub_ = this->create_publisher<std_msgs::msg::Empty>(line_approach_rotate_topic_, 10);

    // Delivery UI interface (status + routes latched for late joiners).
    auto latched = rclcpp::QoS(rclcpp::KeepLast(1)).transient_local();
    status_pub_ = this->create_publisher<std_msgs::msg::String>(status_topic_, latched);
    routes_pub_ = this->create_publisher<std_msgs::msg::String>(routes_topic_, latched);

    go_sub_ = this->create_subscription<std_msgs::msg::String>(
        go_topic_, 10,
        std::bind(&ArucoStationDetector::goCallback, this, std::placeholders::_1));
    unloaded_sub_ = this->create_subscription<std_msgs::msg::Empty>(
        unloaded_topic_, 10,
        std::bind(&ArucoStationDetector::unloadedCallback, this, std::placeholders::_1));

    publishAvailableRoutes();
    publishStatus();

    RCLCPP_INFO(this->get_logger(),
                "ArUco station detector + delivery mission started.\n"
                "  image_topic        : %s\n"
                "  go / unloaded      : %s  /  %s\n"
                "  line start/stop    : %s  /  %s\n"
                "  rotate / appr-rot  : %s  /  %s\n"
                "  status / routes    : %s  /  %s\n"
                "  confirm frames     : %d   lost timeout : %.2fs\n"
                "  pre_leg_wait       : %.1fs\n"
                "  rotate_on_go=%s  rotate_on_unloaded=%s  initial_store_seen=%d",
                image_topic_.c_str(), go_topic_.c_str(), unloaded_topic_.c_str(),
                line_start_topic_.c_str(), line_stop_topic_.c_str(),
                line_rotate_topic_.c_str(), line_approach_rotate_topic_.c_str(),
                status_topic_.c_str(), routes_topic_.c_str(),
                min_confirm_frames_, target_lost_timeout_sec_,
                pre_leg_wait_sec_,
                rotate_on_go_ ? "true" : "false",
                rotate_on_unloaded_ ? "true" : "false",
                initial_store_seen_);
  }

private:
  enum class State { IDLE, WAITING, OUTBOUND, ARRIVED, RETURNING };

  // What kind of follower signal a pending (waiting) leg should fire when its
  // pre-leg wait elapses.
  enum class LegKind { START, ROTATE, APPROACH_ROTATE };

  static const char * stateToString(State s)
  {
    switch (s) {
      case State::IDLE:      return "IDLE";
      case State::WAITING:   return "WAITING";
      case State::OUTBOUND:  return "OUTBOUND";
      case State::ARRIVED:   return "ARRIVED";
      case State::RETURNING: return "RETURNING";
    }
    return "IDLE";
  }

  std::string stationNameForId(int id) const
  {
    auto it = station_names_.find(id);
    return (it != station_names_.end()) ? it->second : ("ID " + std::to_string(id));
  }

  static std::string trim(const std::string & s)
  {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
  }

  void setState(State s)
  {
    state_ = s;
    publishStatus();
  }

  void publishStatus()
  {
    std_msgs::msg::String m;
    m.data = std::string("{\"state\": \"") + stateToString(state_) +
             "\", \"route\": \"" + route_name_ +
             "\", \"map\": \"" + map_name_ + "\"}";
    status_pub_->publish(m);
  }

  void publishAvailableRoutes()
  {
    std::string routes;
    bool first = true;
    for (const auto & kv : station_names_) {
      if (kv.first == store_id_) continue;  // Store is the return point, not a destination
      if (!first) routes += ", ";
      routes += "\"" + kv.second + "\"";
      first = false;
    }
    std_msgs::msg::String m;
    m.data = std::string("{\"map\": \"") + map_name_ + "\", \"routes\": [" + routes + "]}";
    routes_pub_->publish(m);
  }

  // Fire the follower signal for a leg kind.
  void fireLegSignal(LegKind kind)
  {
    switch (kind) {
      case LegKind::APPROACH_ROTATE:
        line_approach_rotate_pub_->publish(std_msgs::msg::Empty{}); // approach (yellow bias) -> spin -> follow
        break;
      case LegKind::ROTATE:
        line_rotate_pub_->publish(std_msgs::msg::Empty{});          // spin -> follow
        break;
      case LegKind::START:
      default:
        line_start_pub_->publish(std_msgs::msg::Empty{});           // drive immediately
        break;
    }
  }

  // Schedule a leg to begin after the pre-leg wait. Arms the target now (so the
  // detector is watching the moment the robot moves) but delays the follower
  // signal. `next_state` is the state to enter once the wait elapses.
  void scheduleLeg(int target_id, LegKind kind, State next_state)
  {
    target_id_ = target_id;
    target_armed_ = false;
    consecutive_target_frames_ = 0;
    last_target_seen_ = this->now();

    pending_kind_  = kind;
    pending_state_ = next_state;

    setState(State::WAITING);

    // One-shot timer. Recreate each time (canceling any previous).
    if (wait_timer_) wait_timer_->cancel();
    const auto wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(pre_leg_wait_sec_));
    wait_timer_ = this->create_wall_timer(
        wait_ns, std::bind(&ArucoStationDetector::onWaitElapsed, this));

    RCLCPP_INFO(this->get_logger(),
                "Pre-leg wait %.1fs before starting (%s). Clear the robot.",
                pre_leg_wait_sec_,
                kind == LegKind::APPROACH_ROTATE ? "approach-then-rotate" :
                kind == LegKind::ROTATE ? "rotate-180 then follow" : "start");
  }

  // Pre-leg wait elapsed: fire the follower signal and enter the leg state.
  void onWaitElapsed()
  {
    if (wait_timer_) { wait_timer_->cancel(); wait_timer_.reset(); }
    if (state_ != State::WAITING) {
      // Something changed under us (e.g. a stop). Do nothing.
      return;
    }
    // Refresh the lost-timeout anchor so the wait time doesn't count as "gone".
    last_target_seen_ = this->now();
    fireLegSignal(pending_kind_);
    setState(pending_state_);
    RCLCPP_INFO(this->get_logger(),
                "Wait elapsed -- leg started (%s), target marker %d (%s).",
                pending_kind_ == LegKind::APPROACH_ROTATE ? "approach-then-rotate" :
                pending_kind_ == LegKind::ROTATE ? "rotate-180" : "start",
                target_id_, stationNameForId(target_id_).c_str());
  }

  // ---- /delivery/go : start an outbound mission ----
  void goCallback(const std_msgs::msg::String::SharedPtr msg)
  {
    const std::string route = trim(msg->data);
    if (route.empty()) {
      RCLCPP_WARN(this->get_logger(), "[/delivery/go] Empty station name — ignoring");
      return;
    }
    if (state_ != State::IDLE) {
      RCLCPP_WARN(this->get_logger(),
                  "[/delivery/go] Mission already running (state %s) — ignoring \"%s\"",
                  stateToString(state_), route.c_str());
      return;
    }
    auto it = name_to_id_.find(route);
    if (it == name_to_id_.end()) {
      RCLCPP_ERROR(this->get_logger(),
                   "[/delivery/go] Unknown station \"%s\" — no matching marker. Ignoring.",
                   route.c_str());
      return;
    }

    // Outbound rotates only after at least one completed round trip, and now
    // uses the APPROACH-THEN-ROTATE variant (same as unloaded): the follower
    // first drifts toward the yellow (safe) side to clear the cabins/glass,
    // settles, then spins. Uses the same approach params as the unloaded leg.
    const bool rotate = rotate_on_go_ && (store_seen_count_ > 0);
    const LegKind kind = rotate ? LegKind::APPROACH_ROTATE : LegKind::START;

    route_name_ = route;
    scheduleLeg(it->second, kind, State::OUTBOUND);
    RCLCPP_INFO(this->get_logger(),
                "Mission QUEUED → \"%s\" (marker %d). store_seen=%d → %s (after %.1fs wait).",
                route.c_str(), target_id_, store_seen_count_,
                rotate ? "APPROACH-then-ROTATE then follow" : "START (no rotate)",
                pre_leg_wait_sec_);
  }

  // ---- /delivery/unloaded : begin the return leg to the Store ----
  void unloadedCallback(const std_msgs::msg::Empty::SharedPtr)
  {
    if (state_ != State::ARRIVED) {
      RCLCPP_WARN(this->get_logger(),
                  "[/delivery/unloaded] Ignored — state is %s (must be ARRIVED)",
                  stateToString(state_));
      return;
    }

    // Return always rotates (unless the master switch is off), and uses the
    // APPROACH-THEN-ROTATE variant so the follower drifts to the yellow (safe)
    // side before spinning. If the master switch is off, no turn at all.
    const bool rotate = rotate_on_unloaded_;
    const LegKind kind = rotate ? LegKind::APPROACH_ROTATE : LegKind::START;

    RCLCPP_INFO(this->get_logger(), "[/delivery/unloaded] ✓ received — returning to Store");
    scheduleLeg(store_id_, kind, State::RETURNING);  // route_name_ stays the delivery station for the UI
    RCLCPP_INFO(this->get_logger(),
                "RETURNING QUEUED → Store (marker %d). %s (after %.1fs wait).",
                store_id_,
                rotate ? "APPROACH-then-ROTATE then follow" : "START (no rotate)",
                pre_leg_wait_sec_);
  }

  // ---- Per-frame mission logic (runs every frame, target visible or not) ----
  void processMissionDetection(const std::vector<int> & ids, const rclcpp::Time & now)
  {
    // Only track once the leg is actually running (not during the pre-leg wait).
    if (state_ != State::OUTBOUND && state_ != State::RETURNING) return;
    if (target_id_ < 0) return;

    bool target_visible = false;
    for (int id : ids) {
      if (id == target_id_) { target_visible = true; break; }
    }

    if (target_visible) {
      last_target_seen_ = now;
      if (!target_armed_) {
        if (++consecutive_target_frames_ >= min_confirm_frames_) {
          target_armed_ = true;
          RCLCPP_INFO(this->get_logger(),
                      "Target marker %d (%s) confirmed over %d frames — will stop when it leaves view",
                      target_id_, stationNameForId(target_id_).c_str(), min_confirm_frames_);
        }
      }
    } else {
      consecutive_target_frames_ = 0;
      if (target_armed_) {
        const double gone = (now - last_target_seen_).seconds();
        if (gone >= target_lost_timeout_sec_) {
          onTargetReached();
        }
      }
    }
  }

  // ---- Target confirmed then left view: stop right here ----
  void onTargetReached()
  {
    line_stop_pub_->publish(std_msgs::msg::Empty{});  // halts the follower next to the marker
    const std::string reached = stationNameForId(target_id_);

    if (state_ == State::OUTBOUND) {
      target_id_ = -1;
      target_armed_ = false;
      consecutive_target_frames_ = 0;
      setState(State::ARRIVED);
      RCLCPP_INFO(this->get_logger(),
                  "Reached \"%s\" and marker left view — STOP sent. Awaiting /delivery/unloaded.",
                  reached.c_str());
    } else {  // RETURNING
      target_id_ = -1;
      target_armed_ = false;
      consecutive_target_frames_ = 0;
      route_name_.clear();
      ++store_seen_count_;   // a completed round trip -> future /delivery/go legs must rotate
      setState(State::IDLE);
      RCLCPP_INFO(this->get_logger(),
                  "Back at Store and marker left view — STOP sent. Mission complete, IDLE. store_seen=%d",
                  store_seen_count_);
    }
  }

  // ─────────────────────────────────────────────────────────────────────────
  // Image conversion (manual, cv_bridge-free)
  // ─────────────────────────────────────────────────────────────────────────

  cv::Mat toBgr(const sensor_msgs::msg::Image & msg)
  {
    const int h = static_cast<int>(msg.height);
    const int w = static_cast<int>(msg.width);
    const size_t step = static_cast<size_t>(msg.step);

    if (msg.encoding == "bgr8") {
      return cv::Mat(h, w, CV_8UC3,
                     const_cast<uint8_t *>(msg.data.data()), step).clone();
    }
    if (msg.encoding == "rgb8") {
      cv::Mat rgb(h, w, CV_8UC3,
                  const_cast<uint8_t *>(msg.data.data()), step);
      cv::Mat bgr;
      cv::cvtColor(rgb, bgr, cv::COLOR_RGB2BGR);
      return bgr;
    }
    if (msg.encoding == "mono8") {
      cv::Mat gray(h, w, CV_8UC1,
                   const_cast<uint8_t *>(msg.data.data()), step);
      cv::Mat bgr;
      cv::cvtColor(gray, bgr, cv::COLOR_GRAY2BGR);
      return bgr;
    }
    RCLCPP_ERROR_THROTTLE(this->get_logger(), *this->get_clock(), 5000,
                          "Unsupported image encoding: %s", msg.encoding.c_str());
    return cv::Mat();
  }

  sensor_msgs::msg::Image toImageMsg(const cv::Mat & bgr,
                                     const std_msgs::msg::Header & header)
  {
    sensor_msgs::msg::Image out;
    out.header = header;
    out.height = static_cast<uint32_t>(bgr.rows);
    out.width  = static_cast<uint32_t>(bgr.cols);
    out.encoding = "bgr8";
    out.is_bigendian = 0;
    out.step = static_cast<uint32_t>(bgr.cols * 3);
    out.data.resize(static_cast<size_t>(out.step) * bgr.rows);

    if (bgr.isContinuous()) {
      std::memcpy(out.data.data(), bgr.data, out.data.size());
    } else {
      for (int r = 0; r < bgr.rows; ++r) {
        std::memcpy(out.data.data() + static_cast<size_t>(r) * out.step,
                    bgr.ptr(r), out.step);
      }
    }
    return out;
  }

  void imageCallback(const sensor_msgs::msg::Image::SharedPtr msg)
  {
    cv::Mat image = toBgr(*msg);
    if (image.empty()) return;

    cv::Mat gray;
    cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);

    std::vector<int> ids;
    std::vector<std::vector<cv::Point2f>> corners, rejected;

#if CV_VERSION_MAJOR > 4 || (CV_VERSION_MAJOR == 4 && CV_VERSION_MINOR >= 7)
    detector_->detectMarkers(gray, corners, ids, rejected);
#else
    cv::aruco::detectMarkers(gray, dictionary_, corners, ids, detector_params_, rejected);
#endif

    const rclcpp::Time now = this->now();

    // Mission logic runs every frame (target visible or not) so the out-of-view
    // timeout is evaluated even on empty frames.
    processMissionDetection(ids, now);

    // Cooldown-limited detected_station publishing (unchanged behavior).
    for (size_t i = 0; i < ids.size(); ++i) {
      const int id = ids[i];

      std::string name;
      auto it = station_names_.find(id);
      if (it != station_names_.end()) {
        name = it->second;
      } else {
        name = "Unknown station (ID " + std::to_string(id) + ")";
      }

      auto last = last_seen_.find(id);
      if (last == last_seen_.end() ||
          (now - last->second).seconds() > detection_cooldown_sec_)
      {
        RCLCPP_INFO(this->get_logger(), "Detected marker ID %d -> Station: %s",
                    id, name.c_str());

        std_msgs::msg::String out;
        out.data = name;
        station_pub_->publish(out);

        last_seen_[id] = now;
      }
    }

    // Debug image with drawn markers + station labels
    if (publish_debug_image_ && debug_image_pub_->get_subscription_count() > 0) {
      cv::Mat annotated = image.clone();
      if (!ids.empty()) {
        cv::aruco::drawDetectedMarkers(annotated, corners, ids);
        for (size_t i = 0; i < ids.size(); ++i) {
          auto it = station_names_.find(ids[i]);
          const std::string label =
              (it != station_names_.end()) ? it->second : "Unknown";
          const cv::Point2f & tl = corners[i][0];
          cv::putText(annotated, label,
                      cv::Point(static_cast<int>(tl.x), static_cast<int>(tl.y) - 12),
                      cv::FONT_HERSHEY_SIMPLEX, 0.9, cv::Scalar(0, 255, 0), 2);
        }
      }
      debug_image_pub_->publish(toImageMsg(annotated, msg->header));
    }
  }

  // Parameters
  std::string image_topic_;
  bool publish_debug_image_;
  double detection_cooldown_sec_;

  // Mission params
  int min_confirm_frames_;
  double target_lost_timeout_sec_;
  std::string map_name_;
  double pre_leg_wait_sec_;
  bool rotate_on_go_, rotate_on_unloaded_;
  int initial_store_seen_;
  std::string line_start_topic_, line_stop_topic_, line_rotate_topic_, line_approach_rotate_topic_;
  std::string go_topic_, unloaded_topic_, status_topic_, routes_topic_;

  // ArUco
#if CV_VERSION_MAJOR > 4 || (CV_VERSION_MAJOR == 4 && CV_VERSION_MINOR >= 7)
  cv::aruco::Dictionary dictionary_;
  cv::aruco::DetectorParameters detector_params_;
  std::unique_ptr<cv::aruco::ArucoDetector> detector_;
#else
  cv::Ptr<cv::aruco::Dictionary> dictionary_;
  cv::Ptr<cv::aruco::DetectorParameters> detector_params_;
#endif

  // Station map + rate limiting
  std::map<int, std::string> station_names_;
  std::map<std::string, int> name_to_id_;
  std::map<int, rclcpp::Time> last_seen_;
  int store_id_ = 3;

  // Mission state (single-threaded executor → no lock needed)
  State state_ = State::IDLE;
  std::string route_name_;
  int target_id_ = -1;
  bool target_armed_ = false;
  int consecutive_target_frames_ = 0;
  rclcpp::Time last_target_seen_;
  int store_seen_count_ = 0;   // # of completed returns; gates the outbound rotation

  // Pre-leg wait
  LegKind pending_kind_  = LegKind::START;
  State   pending_state_ = State::OUTBOUND;
  rclcpp::TimerBase::SharedPtr wait_timer_;

  // ROS
  rclcpp::Subscription<sensor_msgs::msg::Image>::SharedPtr image_sub_;
  rclcpp::Publisher<std_msgs::msg::String>::SharedPtr station_pub_;
  rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr debug_image_pub_;

  rclcpp::Publisher<std_msgs::msg::Empty>::SharedPtr line_start_pub_;
  rclcpp::Publisher<std_msgs::msg::Empty>::SharedPtr line_stop_pub_;
  rclcpp::Publisher<std_msgs::msg::Empty>::SharedPtr line_rotate_pub_;
  rclcpp::Publisher<std_msgs::msg::Empty>::SharedPtr line_approach_rotate_pub_;
  rclcpp::Publisher<std_msgs::msg::String>::SharedPtr status_pub_;
  rclcpp::Publisher<std_msgs::msg::String>::SharedPtr routes_pub_;
  rclcpp::Subscription<std_msgs::msg::String>::SharedPtr go_sub_;
  rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr unloaded_sub_;
};

int main(int argc, char ** argv)
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<ArucoStationDetector>());
  rclcpp::shutdown();
  return 0;
}