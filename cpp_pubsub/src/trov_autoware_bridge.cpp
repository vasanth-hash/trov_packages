#include <rclcpp/rclcpp.hpp>
#include <autoware_control_msgs/msg/control.hpp>
#include <mavros_msgs/msg/manual_control.hpp>
#include <nav_msgs/msg/odometry.hpp>
#include <autoware_vehicle_msgs/msg/velocity_report.hpp>
#include <autoware_vehicle_msgs/msg/steering_report.hpp>
#include <algorithm>
#include <cmath>

enum class DriveState { STRAIGHT, SLOWING, STOPPING, PIVOT, STALLED };

class TrovAutowareBridge : public rclcpp::Node {
public:
  TrovAutowareBridge() : Node("trov_autoware_bridge") {

    control_sub_ = create_subscription<autoware_control_msgs::msg::Control>(
      "/control/command/control_cmd", 10,
      std::bind(&TrovAutowareBridge::control_callback, this, std::placeholders::_1));

    odom_sub_ = create_subscription<nav_msgs::msg::Odometry>(
      "/odom", 10,
      std::bind(&TrovAutowareBridge::odom_callback, this, std::placeholders::_1));

    pub_ = create_publisher<mavros_msgs::msg::ManualControl>(
      "/mavros/manual_control/send", 10);

    vel_pub_ = create_publisher<autoware_vehicle_msgs::msg::VelocityReport>(
      "/vehicle/status/velocity_status", 10);

    steer_pub_ = create_publisher<autoware_vehicle_msgs::msg::SteeringReport>(
      "/vehicle/status/steering_status", 10);

    RCLCPP_INFO(get_logger(),
      "TroV Autoware Bridge started — max_speed=%.2f max_output=%.0f pivot_output=%.0f "
      "ang_threshold=%.3f ang_slowzone=%.3f stop_duration_ms=%d "
      "stall_check_ms=%d stall_dist=%.4f stall_zero_ms=%d",
      MAX_SPEED_, MAX_OUTPUT_, PIVOT_OUTPUT_, ANG_THRESHOLD_, ANG_SLOW_ZONE_,
      STOP_DURATION_MS_, STALL_CHECK_MS_, STALL_DIST_THRESHOLD_,
      STALL_ZERO_MS_);
  }

private:
  // ── Drive constants ────────────────────────────────────────────────────
  static constexpr double WHEEL_BASE_       = 0.78;
  static constexpr double MAX_SPEED_        = 1.5;
  static constexpr double MAX_OUTPUT_       = 450.0;
  static constexpr double MIN_OUTPUT_       = 0.0;
  static constexpr double DEADZONE_         = 0.09;
  static constexpr double PIVOT_OUTPUT_     = 500.0;
  static constexpr double ANG_THRESHOLD_    = 0.30;
  static constexpr double ANG_SLOW_ZONE_    = 0.20;
  static constexpr double SLOW_OUTPUT_      = 150.0;
  static constexpr double MAX_STEER_        = 1.0;
  static constexpr int    STOP_DURATION_MS_ = 2000;

  // ── Stall-detection constants ──────────────────────────────────────────
  static constexpr int    STALL_CHECK_MS_        = 1000;
  static constexpr double STALL_DIST_THRESHOLD_  = 0.02;
  static constexpr int    STALL_ZERO_MS_         = 1000;

  // ── Runtime state ──────────────────────────────────────────────────────
  DriveState state_    = DriveState::STRAIGHT;
  rclcpp::Time stop_start_;
  double last_ang_     = 0.0;

  // Stall tracking
  rclcpp::Time  stall_window_start_;
  double        stall_window_x_   = 0.0;
  double        stall_window_y_   = 0.0;
  bool          stall_window_set_ = false;
  rclcpp::Time  stall_zero_start_;
  bool          output_is_nonzero_ = false;

  // Latest odom
  double odom_x_        = 0.0;
  double odom_y_        = 0.0;
  double current_speed_ = 0.0;
  double current_ang_z_ = 0.0;
  bool   odom_ok_       = false;

  // ── Odom callback ──────────────────────────────────────────────────────
  void odom_callback(const nav_msgs::msg::Odometry::SharedPtr msg) {
    odom_x_        = msg->pose.pose.position.x;
    odom_y_        = msg->pose.pose.position.y;
    current_speed_ = msg->twist.twist.linear.x;
    current_ang_z_ = msg->twist.twist.angular.z;
    odom_ok_       = true;

    // Publish velocity status back to Autoware
    autoware_vehicle_msgs::msg::VelocityReport vel_report;
    vel_report.header.stamp          = msg->header.stamp;
    vel_report.header.frame_id       = "base_link";
    vel_report.longitudinal_velocity = current_speed_;
    vel_report.lateral_velocity      = 0.0;
    vel_report.heading_rate          = current_ang_z_;
    vel_pub_->publish(vel_report);

    // Convert angular velocity to equivalent steering angle for Autoware
    double steer_angle = 0.0;
    if (std::fabs(current_speed_) > 0.01) {
      steer_angle = std::atan2(current_ang_z_ * WHEEL_BASE_, current_speed_);
    }
    autoware_vehicle_msgs::msg::SteeringReport steer_report;
    steer_report.stamp               = msg->header.stamp;
    steer_report.steering_tire_angle = steer_angle;
    steer_pub_->publish(steer_report);
  }

  // ── Control callback ───────────────────────────────────────────────────
  void control_callback(const autoware_control_msgs::msg::Control::SharedPtr msg) {
    mavros_msgs::msg::ManualControl mc;
    mc.header.stamp = now();
    mc.x = 0; mc.y = 0; mc.z = 0; mc.r = 0; mc.buttons = 0;

    // Convert Ackermann to linear/angular
    const double target_speed = apply_deadzone(msg->longitudinal.velocity);
    const double steer_angle  = msg->lateral.steering_tire_angle;

    // Compute angular velocity from Ackermann kinematics
    double ang = 0.0;
    if (std::fabs(target_speed) > 0.01) {
      ang = (target_speed * std::tan(steer_angle)) / WHEEL_BASE_;
    } else if (std::fabs(steer_angle) > 0.1) {
      // In-place rotation
      ang = (steer_angle > 0.0) ? ANG_THRESHOLD_ + 0.01 : -(ANG_THRESHOLD_ + 0.01);
    }
    ang = apply_deadzone(ang);

    const double throttle_scale = (MAX_OUTPUT_ - MIN_OUTPUT_) / MAX_SPEED_;

    // ── STALLED: hold zeros until timer expires ────────────────────────
    if (state_ == DriveState::STALLED) {
      const auto elapsed_ms = (now() - stall_zero_start_).nanoseconds() / 1'000'000;
      if (elapsed_ms < STALL_ZERO_MS_) {
        mc.z = 0; mc.y = 0;
        RCLCPP_INFO(get_logger(),
          "autoware cmd [speed=%.3f, steer=%.3f] -> STALLED [z=0, y=0] (%ldms remaining)",
          msg->longitudinal.velocity, steer_angle,
          static_cast<long>(STALL_ZERO_MS_ - elapsed_ms));
        pub_->publish(mc);
        output_is_nonzero_ = false;
        return;
      }
      RCLCPP_INFO(get_logger(), "-> STALLED complete, resuming normal control");
      state_ = DriveState::STRAIGHT;
      reset_stall_window();
    }

    // ── Normal state transitions ─────────────────────────────────────────
    if (state_ != DriveState::STOPPING) {
      if (std::fabs(ang) > ANG_THRESHOLD_) {
        if (state_ != DriveState::PIVOT) {
          state_      = DriveState::STOPPING;
          stop_start_ = now();
          last_ang_   = ang;
          RCLCPP_INFO(get_logger(), "-> entering STOPPING phase (%dms)", STOP_DURATION_MS_);
        }
      } else if (std::fabs(ang) > ANG_SLOW_ZONE_) {
        state_ = DriveState::SLOWING;
      } else {
        state_ = DriveState::STRAIGHT;
      }
    } else {
      last_ang_ = ang;
      const auto elapsed_ms = (now() - stop_start_).nanoseconds() / 1'000'000;
      if (elapsed_ms >= STOP_DURATION_MS_) {
        state_ = DriveState::PIVOT;
        RCLCPP_INFO(get_logger(), "-> STOPPING complete, entering PIVOT");
      }
    }

    // ── Output ────────────────────────────────────────────────────────────
    switch (state_) {
      case DriveState::STRAIGHT:
        mc.z = map_linear_axis(target_speed, throttle_scale);
        mc.y = 0;
        RCLCPP_INFO(get_logger(),
          "autoware cmd [speed=%.3f, steer=%.3f ang=%.3f] -> STRAIGHT [z=%d, y=%d]",
          msg->longitudinal.velocity, steer_angle, ang, mc.z, mc.y);
        break;

      case DriveState::SLOWING:
        mc.z = static_cast<int16_t>(SLOW_OUTPUT_);
        mc.y = 0;
        RCLCPP_INFO(get_logger(),
          "autoware cmd [speed=%.3f, steer=%.3f ang=%.3f] -> SLOWING  [z=%d, y=%d]",
          msg->longitudinal.velocity, steer_angle, ang, mc.z, mc.y);
        break;

      case DriveState::STOPPING:
        mc.z = 0; mc.y = 0;
        RCLCPP_INFO(get_logger(),
          "autoware cmd [speed=%.3f, steer=%.3f ang=%.3f] -> STOPPING [z=%d, y=%d]",
          msg->longitudinal.velocity, steer_angle, ang, mc.z, mc.y);
        break;

      case DriveState::PIVOT:
        mc.z = 0;
        mc.y = (last_ang_ > 0.0)
                 ? -static_cast<int16_t>(PIVOT_OUTPUT_)
                 :  static_cast<int16_t>(PIVOT_OUTPUT_);
        RCLCPP_INFO(get_logger(),
          "autoware cmd [speed=%.3f, steer=%.3f ang=%.3f] -> PIVOT    [z=%d, y=%d]",
          msg->longitudinal.velocity, steer_angle, ang, mc.z, mc.y);
        break;

      case DriveState::STALLED:
        break;
    }

    output_is_nonzero_ = (mc.z != 0 || mc.y != 0);

    // ── Stall detection ───────────────────────────────────────────────────
    const bool in_moving_state =
      (state_ == DriveState::STRAIGHT ||
       state_ == DriveState::SLOWING  ||
       state_ == DriveState::PIVOT);

    if (in_moving_state && output_is_nonzero_ && odom_ok_) {
      if (!stall_window_set_) {
        stall_window_start_ = now();
        stall_window_x_     = odom_x_;
        stall_window_y_     = odom_y_;
        stall_window_set_   = true;
      } else {
        const auto window_ms =
          (now() - stall_window_start_).nanoseconds() / 1'000'000;

        if (window_ms >= STALL_CHECK_MS_) {
          const double dx   = odom_x_ - stall_window_x_;
          const double dy   = odom_y_ - stall_window_y_;
          const double dist = std::sqrt(dx * dx + dy * dy);

          if (dist < STALL_DIST_THRESHOLD_) {
            RCLCPP_WARN(get_logger(),
              "STALL DETECTED: moved only %.4fm in %ldms while commanding motion. "
              "Zeroing output for %dms.",
              dist, static_cast<long>(window_ms), STALL_ZERO_MS_);
            state_            = DriveState::STALLED;
            stall_zero_start_ = now();
            mc.z = 0; mc.y = 0;
            reset_stall_window();
          } else {
            reset_stall_window();
          }
        }
      }
    } else {
      reset_stall_window();
    }

    pub_->publish(mc);
  }

  void reset_stall_window() {
    stall_window_set_ = false;
  }

  double apply_deadzone(double v) const {
    return (std::fabs(v) < DEADZONE_) ? 0.0 : v;
  }

  int16_t map_linear_axis(double input, double scale_val) const {
    if (std::fabs(input) < DEADZONE_) return 0;
    const int16_t sign = (input > 0.0) ? 1 : -1;
    const double  mag  = std::min(std::fabs(input), MAX_SPEED_);
    const double  out  = std::min(MIN_OUTPUT_ + mag * scale_val, MAX_OUTPUT_);
    return static_cast<int16_t>(sign * out);
  }

  rclcpp::Subscription<autoware_control_msgs::msg::Control>::SharedPtr control_sub_;
  rclcpp::Subscription<nav_msgs::msg::Odometry>::SharedPtr             odom_sub_;
  rclcpp::Publisher<mavros_msgs::msg::ManualControl>::SharedPtr        pub_;
  rclcpp::Publisher<autoware_vehicle_msgs::msg::VelocityReport>::SharedPtr vel_pub_;
  rclcpp::Publisher<autoware_vehicle_msgs::msg::SteeringReport>::SharedPtr steer_pub_;
};

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<TrovAutowareBridge>());
  rclcpp::shutdown();
  return 0;
}

// #include <rclcpp/rclcpp.hpp>
// #include <autoware_control_msgs/msg/control.hpp>
// #include <mavros_msgs/msg/manual_control.hpp>
// #include <nav_msgs/msg/odometry.hpp>
// #include <autoware_vehicle_msgs/msg/velocity_report.hpp>
// #include <autoware_vehicle_msgs/msg/steering_report.hpp>
// #include <tf2_ros/transform_broadcaster.h>
// #include <geometry_msgs/msg/transform_stamped.hpp>
// #include <algorithm>
// #include <cmath>

// enum class DriveState { STRAIGHT, SLOWING, STOPPING, PIVOT, STALLED };

// class TrovAutowareBridge : public rclcpp::Node {
// public:
//   TrovAutowareBridge() : Node("trov_autoware_bridge") {

//     control_sub_ = create_subscription<autoware_control_msgs::msg::Control>(
//       "/control/command/control_cmd", 10,
//       std::bind(&TrovAutowareBridge::control_callback, this, std::placeholders::_1));

//     odom_sub_ = create_subscription<nav_msgs::msg::Odometry>(
//       "/odom", 10,
//       std::bind(&TrovAutowareBridge::odom_callback, this, std::placeholders::_1));

//     pub_ = create_publisher<mavros_msgs::msg::ManualControl>(
//       "/mavros/manual_control/send", 10);

//     vel_pub_ = create_publisher<autoware_vehicle_msgs::msg::VelocityReport>(
//       "/vehicle/status/velocity_status", 10);

//     steer_pub_ = create_publisher<autoware_vehicle_msgs::msg::SteeringReport>(
//       "/vehicle/status/steering_status", 10);

//     // TF broadcaster for odom -> base_link
//     tf_broadcaster_ = std::make_shared<tf2_ros::TransformBroadcaster>(this);

//     RCLCPP_INFO(get_logger(),
//       "TroV Autoware Bridge started — max_speed=%.2f max_output=%.0f pivot_output=%.0f "
//       "ang_threshold=%.3f ang_slowzone=%.3f stop_duration_ms=%d "
//       "stall_check_ms=%d stall_dist=%.4f stall_zero_ms=%d",
//       MAX_SPEED_, MAX_OUTPUT_, PIVOT_OUTPUT_, ANG_THRESHOLD_, ANG_SLOW_ZONE_,
//       STOP_DURATION_MS_, STALL_CHECK_MS_, STALL_DIST_THRESHOLD_,
//       STALL_ZERO_MS_);
//   }

// private:
//   // ── Drive constants ────────────────────────────────────────────────────
//   static constexpr double WHEEL_BASE_       = 0.78;
//   static constexpr double MAX_SPEED_        = 1.5;
//   static constexpr double MAX_OUTPUT_       = 450.0;
//   static constexpr double MIN_OUTPUT_       = 0.0;
//   static constexpr double DEADZONE_         = 0.09;
//   static constexpr double PIVOT_OUTPUT_     = 500.0;
//   static constexpr double ANG_THRESHOLD_    = 0.30;
//   static constexpr double ANG_SLOW_ZONE_    = 0.20;
//   static constexpr double SLOW_OUTPUT_      = 150.0;
//   static constexpr double MAX_STEER_        = 1.0;
//   static constexpr int    STOP_DURATION_MS_ = 2000;

//   // ── Stall-detection constants ──────────────────────────────────────────
//   static constexpr int    STALL_CHECK_MS_        = 1000;
//   static constexpr double STALL_DIST_THRESHOLD_  = 0.02;
//   static constexpr int    STALL_ZERO_MS_         = 1000;

//   // ── Runtime state ──────────────────────────────────────────────────────
//   DriveState state_    = DriveState::STRAIGHT;
//   rclcpp::Time stop_start_;
//   double last_ang_     = 0.0;

//   // Stall tracking
//   rclcpp::Time  stall_window_start_;
//   double        stall_window_x_   = 0.0;
//   double        stall_window_y_   = 0.0;
//   bool          stall_window_set_ = false;
//   rclcpp::Time  stall_zero_start_;
//   bool          output_is_nonzero_ = false;

//   // Latest odom
//   double odom_x_        = 0.0;
//   double odom_y_        = 0.0;
//   double current_speed_ = 0.0;
//   double current_ang_z_ = 0.0;
//   bool   odom_ok_       = false;

//   // ── Odom callback ──────────────────────────────────────────────────────
//   void odom_callback(const nav_msgs::msg::Odometry::SharedPtr msg) {
//     odom_x_        = msg->pose.pose.position.x;
//     odom_y_        = msg->pose.pose.position.y;
//     current_speed_ = msg->twist.twist.linear.x;
//     current_ang_z_ = msg->twist.twist.angular.z;
//     odom_ok_       = true;

//     // ── Broadcast odom -> base_link TF ──────────────────────────────────
//     // This is required so Autoware's EKF can maintain the
//     // map -> odom -> base_link chain for localisation.
//     geometry_msgs::msg::TransformStamped tf_msg;
//     tf_msg.header.stamp    = msg->header.stamp;
//     tf_msg.header.frame_id = "odom";
//     tf_msg.child_frame_id  = "base_link";
//     tf_msg.transform.translation.x = msg->pose.pose.position.x;
//     tf_msg.transform.translation.y = msg->pose.pose.position.y;
//     tf_msg.transform.translation.z = msg->pose.pose.position.z;
//     tf_msg.transform.rotation      = msg->pose.pose.orientation;
//     tf_broadcaster_->sendTransform(tf_msg);

//     // ── Publish velocity status back to Autoware ─────────────────────────
//     autoware_vehicle_msgs::msg::VelocityReport vel_report;
//     vel_report.header.stamp          = msg->header.stamp;
//     vel_report.header.frame_id       = "base_link";
//     vel_report.longitudinal_velocity = current_speed_;
//     vel_report.lateral_velocity      = 0.0;
//     vel_report.heading_rate          = current_ang_z_;
//     vel_pub_->publish(vel_report);

//     // ── Convert angular velocity to equivalent steering angle for Autoware
//     double steer_angle = 0.0;
//     if (std::fabs(current_speed_) > 0.01) {
//       steer_angle = std::atan2(current_ang_z_ * WHEEL_BASE_, current_speed_);
//     }
//     autoware_vehicle_msgs::msg::SteeringReport steer_report;
//     steer_report.stamp               = msg->header.stamp;
//     steer_report.steering_tire_angle = steer_angle;
//     steer_pub_->publish(steer_report);
//   }

//   // ── Control callback ───────────────────────────────────────────────────
//   void control_callback(const autoware_control_msgs::msg::Control::SharedPtr msg) {
//     mavros_msgs::msg::ManualControl mc;
//     mc.header.stamp = now();
//     mc.x = 0; mc.y = 0; mc.z = 0; mc.r = 0; mc.buttons = 0;

//     // Convert Ackermann to linear/angular
//     const double target_speed = apply_deadzone(msg->longitudinal.velocity);
//     const double steer_angle  = msg->lateral.steering_tire_angle;

//     // Compute angular velocity from Ackermann kinematics
//     double ang = 0.0;
//     if (std::fabs(target_speed) > 0.01) {
//       ang = (target_speed * std::tan(steer_angle)) / WHEEL_BASE_;
//     } else if (std::fabs(steer_angle) > 0.1) {
//       // In-place rotation
//       ang = (steer_angle > 0.0) ? ANG_THRESHOLD_ + 0.01 : -(ANG_THRESHOLD_ + 0.01);
//     }
//     ang = apply_deadzone(ang);

//     const double throttle_scale = (MAX_OUTPUT_ - MIN_OUTPUT_) / MAX_SPEED_;

//     // ── STALLED: hold zeros until timer expires ────────────────────────
//     if (state_ == DriveState::STALLED) {
//       const auto elapsed_ms = (now() - stall_zero_start_).nanoseconds() / 1'000'000;
//       if (elapsed_ms < STALL_ZERO_MS_) {
//         mc.z = 0; mc.y = 0;
//         RCLCPP_INFO(get_logger(),
//           "autoware cmd [speed=%.3f, steer=%.3f] -> STALLED [z=0, y=0] (%ldms remaining)",
//           msg->longitudinal.velocity, steer_angle,
//           static_cast<long>(STALL_ZERO_MS_ - elapsed_ms));
//         pub_->publish(mc);
//         output_is_nonzero_ = false;
//         return;
//       }
//       RCLCPP_INFO(get_logger(), "-> STALLED complete, resuming normal control");
//       state_ = DriveState::STRAIGHT;
//       reset_stall_window();
//     }

//     // ── Normal state transitions ─────────────────────────────────────────
//     if (state_ != DriveState::STOPPING) {
//       if (std::fabs(ang) > ANG_THRESHOLD_) {
//         if (state_ != DriveState::PIVOT) {
//           state_      = DriveState::STOPPING;
//           stop_start_ = now();
//           last_ang_   = ang;
//           RCLCPP_INFO(get_logger(), "-> entering STOPPING phase (%dms)", STOP_DURATION_MS_);
//         }
//       } else if (std::fabs(ang) > ANG_SLOW_ZONE_) {
//         state_ = DriveState::SLOWING;
//       } else {
//         state_ = DriveState::STRAIGHT;
//       }
//     } else {
//       last_ang_ = ang;
//       const auto elapsed_ms = (now() - stop_start_).nanoseconds() / 1'000'000;
//       if (elapsed_ms >= STOP_DURATION_MS_) {
//         state_ = DriveState::PIVOT;
//         RCLCPP_INFO(get_logger(), "-> STOPPING complete, entering PIVOT");
//       }
//     }

//     // ── Output ────────────────────────────────────────────────────────────
//     switch (state_) {
//       case DriveState::STRAIGHT:
//         mc.z = map_linear_axis(target_speed, throttle_scale);
//         mc.y = 0;
//         RCLCPP_INFO(get_logger(),
//           "autoware cmd [speed=%.3f, steer=%.3f ang=%.3f] -> STRAIGHT [z=%d, y=%d]",
//           msg->longitudinal.velocity, steer_angle, ang, mc.z, mc.y);
//         break;

//       case DriveState::SLOWING:
//         mc.z = static_cast<int16_t>(SLOW_OUTPUT_);
//         mc.y = 0;
//         RCLCPP_INFO(get_logger(),
//           "autoware cmd [speed=%.3f, steer=%.3f ang=%.3f] -> SLOWING  [z=%d, y=%d]",
//           msg->longitudinal.velocity, steer_angle, ang, mc.z, mc.y);
//         break;

//       case DriveState::STOPPING:
//         mc.z = 0; mc.y = 0;
//         RCLCPP_INFO(get_logger(),
//           "autoware cmd [speed=%.3f, steer=%.3f ang=%.3f] -> STOPPING [z=%d, y=%d]",
//           msg->longitudinal.velocity, steer_angle, ang, mc.z, mc.y);
//         break;

//       case DriveState::PIVOT:
//         mc.z = 0;
//         mc.y = (last_ang_ > 0.0)
//                  ? -static_cast<int16_t>(PIVOT_OUTPUT_)
//                  :  static_cast<int16_t>(PIVOT_OUTPUT_);
//         RCLCPP_INFO(get_logger(),
//           "autoware cmd [speed=%.3f, steer=%.3f ang=%.3f] -> PIVOT    [z=%d, y=%d]",
//           msg->longitudinal.velocity, steer_angle, ang, mc.z, mc.y);
//         break;

//       case DriveState::STALLED:
//         break;
//     }

//     output_is_nonzero_ = (mc.z != 0 || mc.y != 0);

//     // ── Stall detection ───────────────────────────────────────────────────
//     const bool in_moving_state =
//       (state_ == DriveState::STRAIGHT ||
//        state_ == DriveState::SLOWING  ||
//        state_ == DriveState::PIVOT);

//     if (in_moving_state && output_is_nonzero_ && odom_ok_) {
//       if (!stall_window_set_) {
//         stall_window_start_ = now();
//         stall_window_x_     = odom_x_;
//         stall_window_y_     = odom_y_;
//         stall_window_set_   = true;
//       } else {
//         const auto window_ms =
//           (now() - stall_window_start_).nanoseconds() / 1'000'000;

//         if (window_ms >= STALL_CHECK_MS_) {
//           const double dx   = odom_x_ - stall_window_x_;
//           const double dy   = odom_y_ - stall_window_y_;
//           const double dist = std::sqrt(dx * dx + dy * dy);

//           if (dist < STALL_DIST_THRESHOLD_) {
//             RCLCPP_WARN(get_logger(),
//               "STALL DETECTED: moved only %.4fm in %ldms while commanding motion. "
//               "Zeroing output for %dms.",
//               dist, static_cast<long>(window_ms), STALL_ZERO_MS_);
//             state_            = DriveState::STALLED;
//             stall_zero_start_ = now();
//             mc.z = 0; mc.y = 0;
//             reset_stall_window();
//           } else {
//             reset_stall_window();
//           }
//         }
//       }
//     } else {
//       reset_stall_window();
//     }

//     pub_->publish(mc);
//   }

//   void reset_stall_window() {
//     stall_window_set_ = false;
//   }

//   double apply_deadzone(double v) const {
//     return (std::fabs(v) < DEADZONE_) ? 0.0 : v;
//   }

//   int16_t map_linear_axis(double input, double scale_val) const {
//     if (std::fabs(input) < DEADZONE_) return 0;
//     const int16_t sign = (input > 0.0) ? 1 : -1;
//     const double  mag  = std::min(std::fabs(input), MAX_SPEED_);
//     const double  out  = std::min(MIN_OUTPUT_ + mag * scale_val, MAX_OUTPUT_);
//     return static_cast<int16_t>(sign * out);
//   }

//   rclcpp::Subscription<autoware_control_msgs::msg::Control>::SharedPtr control_sub_;
//   rclcpp::Subscription<nav_msgs::msg::Odometry>::SharedPtr             odom_sub_;
//   rclcpp::Publisher<mavros_msgs::msg::ManualControl>::SharedPtr        pub_;
//   rclcpp::Publisher<autoware_vehicle_msgs::msg::VelocityReport>::SharedPtr vel_pub_;
//   rclcpp::Publisher<autoware_vehicle_msgs::msg::SteeringReport>::SharedPtr steer_pub_;
//   std::shared_ptr<tf2_ros::TransformBroadcaster>                       tf_broadcaster_;
// };

// int main(int argc, char **argv) {
//   rclcpp::init(argc, argv);
//   rclcpp::spin(std::make_shared<TrovAutowareBridge>());
//   rclcpp::shutdown();
//   return 0;
// }