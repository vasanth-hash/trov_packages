#include <rclcpp/rclcpp.hpp>
#include <geometry_msgs/msg/twist.hpp>
#include <mavros_msgs/msg/manual_control.hpp>
#include <algorithm>
#include <cmath>
#include <string>

class TrovBridgeDrive : public rclcpp::Node {
public:
  TrovBridgeDrive() : Node("trov_drive_bridge") {
    sub_ = create_subscription<geometry_msgs::msg::Twist>(
      "/cmd_vel", 10,
      std::bind(&TrovBridgeDrive::callback, this, std::placeholders::_1));

    pub_ = create_publisher<mavros_msgs::msg::ManualControl>(
      "/mavros/manual_control/send", 10);

    RCLCPP_INFO(get_logger(), "✅ TROV Drive Bridge connected to /cmd_vel (126–500 active range)");
  }

private:
  void callback(const geometry_msgs::msg::Twist::SharedPtr msg) {
    mavros_msgs::msg::ManualControl mc;
    mc.header.stamp = now();

    const double max_speed = 1.5;     //1.5 m/s 
    const double max_output = 600.0;  // Pixhawk full range
    const double min_output = 300.0;  // threshold just above deadzone
    // const double max_output = 1900.0;  // Pixhawk full range
    // const double min_output = 1100.0;  // threshold just above deadzone
    const double scale = (max_output - min_output) / max_speed; // linear map

    double forward = msg->linear.x;   // forward/backward
    double turn = msg->angular.z;     // turn left/right

    // --- Map to ±126–±500 range ---
    auto map_with_deadzone = [&](double input, double scale_val) -> int16_t {
      if (std::fabs(input) < 0.05)   // small joystick noise
        return 0;

      int16_t sign = (input > 0) ? 1 : -1;
      double mag = std::min(std::fabs(input), max_speed);

      // linear mapping into [min_output, max_output]
      double out = min_output + mag * scale_val;
      out = std::min(out, max_output);
      return static_cast<int16_t>(sign * out);
    };

    mc.z = map_with_deadzone(forward, scale);     // forward/back
    mc.y = map_with_deadzone(-turn, max_output - min_output);  // steering
    mc.x = 0;
    mc.r = 0;
    // RCLCPP_INFO(get_logger(),"x: "+ std::to_string(mc.z)+" z: "+std::to_string(mc.y));
    RCLCPP_INFO(this->get_logger(), "x: %.3f z: %.3f", mc.z, mc.y);

    pub_->publish(mc);
  }

  rclcpp::Subscription<geometry_msgs::msg::Twist>::SharedPtr sub_;
  rclcpp::Publisher<mavros_msgs::msg::ManualControl>::SharedPtr pub_;
};

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<TrovBridgeDrive>());
  rclcpp::shutdown();
  return 0;
}
