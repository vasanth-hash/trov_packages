// red_mask_marker_node.cpp  (two-line lane-keeping visualization)
//
// Detects BOTH red boundary lines (left + right edge of the lane), and
// publishes markers for: each line's contour outline, the lane-center
// point (midpoint between the two lines -- this is what the controller
// steers to), and the ROI reference box. All backprojected into 3D using
// aligned depth + camera intrinsics so they show up correctly positioned
// in RViz.
//
// Topics (remappable via parameters):
//   in  color_topic        default: /camera/camera/color/image_raw
//   in  depth_topic        default: /camera/camera/aligned_depth_to_color/image_raw
//   in  camera_info_topic  default: /camera/camera/color/camera_info
//   out marker_topic       default: /line_follower/mask_markers
//
// Marker ids:
//   0 - LINE_STRIP, left boundary line contour (red)
//   4 - LINE_STRIP, right boundary line contour (orange)
//   1 - SPHERE, lane center (midpoint between the two lines) (blue)
//   2 - LINE_STRIP, ROI reference box (yellow)

#include <memory>
#include <vector>
#include <cmath>
#include <algorithm>

#include "rclcpp/rclcpp.hpp"
#include "sensor_msgs/msg/image.hpp"
#include "sensor_msgs/msg/camera_info.hpp"
#include "visualization_msgs/msg/marker_array.hpp"
#include "cv_bridge/cv_bridge.h"
#include "image_geometry/pinhole_camera_model.h"
#include "message_filters/subscriber.h"
#include "message_filters/synchronizer.h"
#include "message_filters/sync_policies/approximate_time.h"

#include <opencv2/opencv.hpp>

using ImageMsg = sensor_msgs::msg::Image;
using CameraInfoMsg = sensor_msgs::msg::CameraInfo;
using SyncPolicy = message_filters::sync_policies::ApproximateTime<ImageMsg, ImageMsg>;

class RedMaskMarkerNode : public rclcpp::Node
{
public:
  RedMaskMarkerNode() : Node("red_mask_marker_node")
  {
    color_topic_ = declare_parameter<std::string>("color_topic", "/camera/camera/color/image_raw");
    depth_topic_ = declare_parameter<std::string>("depth_topic", "/camera/camera/aligned_depth_to_color/image_raw");
    camera_info_topic_ = declare_parameter<std::string>("camera_info_topic", "/camera/camera/color/camera_info");
    marker_topic_ = declare_parameter<std::string>("marker_topic", "/line_follower/mask_markers");

    roi_top_frac_ = declare_parameter<double>("roi_top_frac", 0.55);
    roi_bottom_frac_ = declare_parameter<double>("roi_bottom_frac", 1.0);
    contour_epsilon_ = declare_parameter<int>("contour_approx_epsilon", 4);
    min_line_area_ = declare_parameter<double>("min_line_area", 150.0);
    depth_scale_ = declare_parameter<double>("depth_scale_to_meters", 0.001);
    default_lane_width_px_ = declare_parameter<double>("default_lane_width_px", 400.0);
    lane_width_alpha_ = declare_parameter<double>("lane_width_alpha", 0.1);
    lane_width_estimate_px_ = default_lane_width_px_;

    lower_red1_ = cv::Scalar(0, 100, 80);
    upper_red1_ = cv::Scalar(10, 255, 255);
    lower_red2_ = cv::Scalar(170, 100, 80);
    upper_red2_ = cv::Scalar(180, 255, 255);

    marker_pub_ = create_publisher<visualization_msgs::msg::MarkerArray>(marker_topic_, 10);

    camera_info_sub_ = create_subscription<CameraInfoMsg>(
      camera_info_topic_, rclcpp::SensorDataQoS(),
      [this](const CameraInfoMsg::SharedPtr msg) {
        if (!have_camera_info_) {
          RCLCPP_INFO(get_logger(), "Received camera_info (%dx%d).", msg->width, msg->height);
        }
        cam_model_.fromCameraInfo(msg);
        have_camera_info_ = true;
      });

    rclcpp::QoS image_qos = rclcpp::SensorDataQoS();
    color_sub_.subscribe(this, color_topic_, image_qos.get_rmw_qos_profile());
    depth_sub_.subscribe(this, depth_topic_, image_qos.get_rmw_qos_profile());
    sync_ = std::make_shared<message_filters::Synchronizer<SyncPolicy>>(
      SyncPolicy(10), color_sub_, depth_sub_);
    sync_->registerCallback(
      std::bind(&RedMaskMarkerNode::imageCb, this, std::placeholders::_1, std::placeholders::_2));

    RCLCPP_INFO(get_logger(), "red_mask_marker_node (two-line) started. Waiting for camera_info + synced color/depth...");
  }

private:
  bool backproject(double u, double v, double depth_m, geometry_msgs::msg::Point &out)
  {
    if (!have_camera_info_ || depth_m <= 0.0 || std::isnan(depth_m)) {
      return false;
    }
    cv::Point3d ray = cam_model_.projectPixelTo3dRay(cv::Point2d(u, v));
    out.x = ray.x * depth_m;
    out.y = ray.y * depth_m;
    out.z = ray.z * depth_m;
    return true;
  }

  double sampleDepth(const cv::Mat &depth, int u, int v, int win = 3)
  {
    double sum = 0.0;
    int count = 0;
    for (int dy = -win; dy <= win; ++dy) {
      for (int dx = -win; dx <= win; ++dx) {
        int yy = v + dy, xx = u + dx;
        if (yy < 0 || yy >= depth.rows || xx < 0 || xx >= depth.cols) continue;
        double d = 0.0;
        if (depth.type() == CV_16UC1) {
          uint16_t raw = depth.at<uint16_t>(yy, xx);
          if (raw == 0) continue;
          d = static_cast<double>(raw) * depth_scale_;
        } else if (depth.type() == CV_32FC1) {
          float raw = depth.at<float>(yy, xx);
          if (raw <= 0.0f || std::isnan(raw)) continue;
          d = static_cast<double>(raw);
        } else {
          continue;
        }
        sum += d;
        count++;
      }
    }
    if (count == 0) return -1.0;
    return sum / count;
  }

  // Backproject a contour (in ROI-local coords) into a 3D LINE_STRIP marker.
  visualization_msgs::msg::Marker makeContourMarker(
    const std::vector<cv::Point> &contour, int roi_y_offset, const cv::Mat &depth,
    const std_msgs::msg::Header &header, int id, float r, float g, float b)
  {
    visualization_msgs::msg::Marker marker;
    marker.header = header;
    marker.ns = "lane_lines";
    marker.id = id;
    marker.type = visualization_msgs::msg::Marker::LINE_STRIP;
    marker.action = visualization_msgs::msg::Marker::ADD;
    marker.scale.x = 0.01;
    marker.color.r = r; marker.color.g = g; marker.color.b = b; marker.color.a = 1.0f;
    marker.lifetime = rclcpp::Duration::from_seconds(0.2);

    std::vector<cv::Point> approx;
    cv::approxPolyDP(contour, approx, contour_epsilon_, true);
    for (const auto &pt : approx) {
      int u = pt.x;
      int v = pt.y + roi_y_offset;
      double d = sampleDepth(depth, u, v);
      geometry_msgs::msg::Point p3d;
      if (backproject(u, v, d, p3d)) {
        marker.points.push_back(p3d);
      }
    }
    if (!marker.points.empty()) {
      marker.points.push_back(marker.points.front());
    }
    return marker;
  }

  void imageCb(const ImageMsg::ConstSharedPtr &color_msg, const ImageMsg::ConstSharedPtr &depth_msg)
  {
    if (!have_camera_info_) return;
    if (!have_first_frame_) {
      RCLCPP_INFO(get_logger(), "First synced color/depth pair received - detection is now running.");
      have_first_frame_ = true;
    }

    cv_bridge::CvImageConstPtr color_cv, depth_cv;
    try {
      color_cv = cv_bridge::toCvShare(color_msg, "bgr8");
      depth_cv = cv_bridge::toCvShare(depth_msg);
    } catch (const cv_bridge::Exception &e) {
      RCLCPP_ERROR(get_logger(), "cv_bridge error: %s", e.what());
      return;
    }

    const cv::Mat &frame = color_cv->image;
    const cv::Mat &depth = depth_cv->image;
    int h = frame.rows, w = frame.cols;
    double image_center_x = w / 2.0;
    int top = static_cast<int>(h * roi_top_frac_);
    int bottom = static_cast<int>(h * roi_bottom_frac_);
    cv::Rect roi_rect(0, top, w, bottom - top);
    cv::Mat roi = frame(roi_rect);

    cv::Mat hsv, mask1, mask2, mask;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    cv::inRange(hsv, lower_red1_, upper_red1_, mask1);
    cv::inRange(hsv, lower_red2_, upper_red2_, mask2);
    cv::bitwise_or(mask1, mask2, mask);
    cv::Mat kernel = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5));
    cv::morphologyEx(mask, mask, cv::MORPH_OPEN, kernel);
    cv::morphologyEx(mask, mask, cv::MORPH_CLOSE, kernel);

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(mask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    // keep contours above the area threshold, sorted largest-first, top 2 = the two lane lines
    std::vector<std::vector<cv::Point>> lines;
    for (auto &c : contours) {
      if (cv::contourArea(c) >= min_line_area_) lines.push_back(c);
    }
    std::sort(lines.begin(), lines.end(), [](const std::vector<cv::Point> &a, const std::vector<cv::Point> &b) {
      return cv::contourArea(a) > cv::contourArea(b);
    });
    if (lines.size() > 2) lines.resize(2);

    visualization_msgs::msg::MarkerArray marker_array;
    std_msgs::msg::Header header = color_msg->header;
    publishRoiMarker(marker_array, header, roi_rect, depth);

    // compute centroid x (ROI-local) for each retained line
    std::vector<std::pair<double, size_t>> centroids; // (cx, index into lines)
    for (size_t i = 0; i < lines.size(); ++i) {
      cv::Moments m = cv::moments(lines[i]);
      if (m.m00 > 1e-3) {
        centroids.push_back({m.m10 / m.m00, i});
      }
    }
    std::sort(centroids.begin(), centroids.end());

    double lane_center_x = -1.0;
    double lane_center_y_roi = (roi_rect.height) / 2.0; // just for centroid vertical placement

    if (centroids.size() == 2) {
      double left_cx = centroids[0].first, right_cx = centroids[1].first;
      double measured_width = right_cx - left_cx;
      if (measured_width > 50.0) {
        lane_width_estimate_px_ = lane_width_alpha_ * measured_width
          + (1.0 - lane_width_alpha_) * lane_width_estimate_px_;
      }
      lane_center_x = (left_cx + right_cx) / 2.0;

      marker_array.markers.push_back(makeContourMarker(
        lines[centroids[0].second], roi_rect.y, depth, header, 0, 1.0f, 0.0f, 0.0f)); // left = red
      marker_array.markers.push_back(makeContourMarker(
        lines[centroids[1].second], roi_rect.y, depth, header, 4, 1.0f, 0.55f, 0.0f)); // right = orange

    } else if (centroids.size() == 1) {
      double cx = centroids[0].first;
      lane_center_x = (cx < image_center_x) ? cx + lane_width_estimate_px_ / 2.0
                                             : cx - lane_width_estimate_px_ / 2.0;
      marker_array.markers.push_back(makeContourMarker(
        lines[centroids[0].second], roi_rect.y, depth, header, 0, 1.0f, 1.0f, 0.0f)); // single visible = yellow-red
    }

    if (lane_center_x >= 0.0) {
      int cu = static_cast<int>(lane_center_x);
      int cv_ = static_cast<int>(lane_center_y_roi) + roi_rect.y;
      double d = sampleDepth(depth, cu, cv_, 5);
      geometry_msgs::msg::Point center_pt;
      if (backproject(cu, cv_, d, center_pt)) {
        visualization_msgs::msg::Marker center_marker;
        center_marker.header = header;
        center_marker.ns = "lane_lines";
        center_marker.id = 1;
        center_marker.type = visualization_msgs::msg::Marker::SPHERE;
        center_marker.action = visualization_msgs::msg::Marker::ADD;
        center_marker.pose.position = center_pt;
        center_marker.pose.orientation.w = 1.0;
        center_marker.scale.x = center_marker.scale.y = center_marker.scale.z = 0.06;
        center_marker.color.r = 0.0f; center_marker.color.g = 0.3f; center_marker.color.b = 1.0f; center_marker.color.a = 1.0f;
        center_marker.lifetime = rclcpp::Duration::from_seconds(0.2);
        marker_array.markers.push_back(center_marker);
      }
    }

    marker_pub_->publish(marker_array);
  }

  void publishRoiMarker(visualization_msgs::msg::MarkerArray &marker_array,
                        const std_msgs::msg::Header &header,
                        const cv::Rect &roi_rect,
                        const cv::Mat &depth)
  {
    struct Corner { int u, v; };
    std::vector<Corner> corners = {
      {roi_rect.x, roi_rect.y},
      {roi_rect.x + roi_rect.width - 1, roi_rect.y},
      {roi_rect.x + roi_rect.width - 1, roi_rect.y + roi_rect.height - 1},
      {roi_rect.x, roi_rect.y + roi_rect.height - 1},
    };

    visualization_msgs::msg::Marker roi_marker;
    roi_marker.header = header;
    roi_marker.ns = "roi_box";
    roi_marker.id = 2;
    roi_marker.type = visualization_msgs::msg::Marker::LINE_STRIP;
    roi_marker.action = visualization_msgs::msg::Marker::ADD;
    roi_marker.scale.x = 0.005;
    roi_marker.color.r = 1.0f; roi_marker.color.g = 0.9f; roi_marker.color.b = 0.0f; roi_marker.color.a = 0.8f;
    roi_marker.lifetime = rclcpp::Duration::from_seconds(0.2);

    bool any_valid = false;
    for (const auto &c : corners) {
      double d = sampleDepth(depth, c.u, c.v, 3);
      geometry_msgs::msg::Point p3d;
      if (backproject(c.u, c.v, d, p3d)) {
        roi_marker.points.push_back(p3d);
        any_valid = true;
      }
    }
    if (any_valid && !roi_marker.points.empty()) {
      roi_marker.points.push_back(roi_marker.points.front());
      marker_array.markers.push_back(roi_marker);
    }
  }

  std::string color_topic_, depth_topic_, camera_info_topic_, marker_topic_;
  double roi_top_frac_, roi_bottom_frac_, min_line_area_, depth_scale_;
  double default_lane_width_px_, lane_width_alpha_, lane_width_estimate_px_;
  int contour_epsilon_;
  cv::Scalar lower_red1_, upper_red1_, lower_red2_, upper_red2_;

  bool have_camera_info_ = false;
  bool have_first_frame_ = false;
  image_geometry::PinholeCameraModel cam_model_;

  rclcpp::Publisher<visualization_msgs::msg::MarkerArray>::SharedPtr marker_pub_;
  rclcpp::Subscription<CameraInfoMsg>::SharedPtr camera_info_sub_;
  message_filters::Subscriber<ImageMsg> color_sub_;
  message_filters::Subscriber<ImageMsg> depth_sub_;
  std::shared_ptr<message_filters::Synchronizer<SyncPolicy>> sync_;
};

int main(int argc, char **argv)
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<RedMaskMarkerNode>());
  rclcpp::shutdown();
  return 0;
}