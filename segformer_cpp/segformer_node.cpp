// segformer_node.cpp
// Full C++ port of segformer_node.py using TorchScript + libtorch

#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>
#include <cmath>

#include "rclcpp/rclcpp.hpp"
#include "sensor_msgs/msg/image.hpp"
#include "sensor_msgs/msg/camera_info.hpp"
#include "sensor_msgs/msg/point_cloud2.hpp"
#include "sensor_msgs/point_cloud2_iterator.hpp"
#include "std_msgs/msg/header.hpp"
#include "nav_msgs/msg/occupancy_grid.hpp"
#include "cv_bridge/cv_bridge.h"

#include <opencv2/opencv.hpp>
#include <torch/script.h>
#include <torch/torch.h>

// ── tiny JSON parser ─────────────────────────────────────────────────────────
#include <regex>
static std::unordered_map<int, std::string> load_id2label(const std::string & path)
{
  std::ifstream f(path);
  std::string content((std::istreambuf_iterator<char>(f)),
                       std::istreambuf_iterator<char>());
  std::unordered_map<int, std::string> m;
  std::regex re("\"(\\d+)\"\\s*:\\s*\"([^\"]+)\"");
  for (auto it = std::sregex_iterator(content.begin(), content.end(), re);
       it != std::sregex_iterator(); ++it)
  {
    m[std::stoi((*it)[1].str())] = (*it)[2].str();
  }
  return m;
}

// ── ImageNet mean/std ────────────────────────────────────────────────────────
static const float MEAN[3] = {0.485f, 0.456f, 0.406f};
static const float STD[3]  = {0.229f, 0.224f, 0.225f};

// ── timing helpers ────────────────────────────────────────────────────────────
using Clock = std::chrono::steady_clock;
static Clock::time_point now_tp() { return Clock::now(); }
static double elapsed_s(Clock::time_point t0)
{
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

class SegFormerNode : public rclcpp::Node
{
public:
  SegFormerNode() : Node("segformer_traversability")
  {
    auto t0 = now_tp();

    infer_h_ = 320;
    infer_w_ = 320;

    // ── debug costmap params ──────────────────────────────────────────────
    // A local 2D occupancy grid centred on the camera showing what
    // semantic_obstacle_points would mark.  Easy to add as an OccupancyGrid
    // display in RViz for quick debugging.
    costmap_res_    = 0.05f;   // metres per cell
    costmap_width_  = 200;     // cells  → 10 m
    costmap_height_ = 200;     // cells  → 10 m

    const std::string model_pt   = "/home/nvidia/segimage/models/segformer_b5_traced.pt";
    const std::string label_json = "/home/nvidia/segimage/models/id2label.json";

    // ── load model ────────────────────────────────────────────────────────
    RCLCPP_INFO(get_logger(), "Loading TorchScript model...");
    try {
      model_ = torch::jit::load(model_pt, torch::kCUDA);
      model_.eval();
      model_.to(torch::kHalf);
    } catch (const c10::Error & e) {
      RCLCPP_FATAL(get_logger(), "Failed to load model: %s", e.what());
      throw;
    }
    RCLCPP_INFO(get_logger(), "Model loaded in %.2f s", elapsed_s(t0));

    // ── load labels ───────────────────────────────────────────────────────
    auto id2label = load_id2label(label_json);
    num_classes_ = 0;
    for (auto & [id, _] : id2label) num_classes_ = std::max(num_classes_, id + 1);

    std::unordered_set<std::string> safe_cls = {
      "road","path","sidewalk","earth","ground","dirt road",
      "gravel","sand","grass","field","land","runway",
      "floor","floor tile","tile","carpet","mat","rug"
    };
    std::unordered_set<std::string> risky_cls = {
      "stairs","step","ramp","hill","rock","mountain",
      "plant","vegetation","bush","flower",
      "sofa","chair","table","bed","desk","bench",
      "couch","armchair","cabinet","countertop"
    };

    id2trav_bgr_.resize(num_classes_, {0, 0, 255});
    id2sem_bgr_.resize(num_classes_,  {180, 180, 180});

    std::unordered_map<std::string, cv::Vec3b> sem_colors = {
      {"floor",{200,200,200}},{"road",{140,140,140}},
      {"grass",{7,250,4}},    {"path",{0,31,255}},
      {"wall",{120,120,120}}, {"building",{120,120,180}},
      {"sky",{230,230,6}},    {"tree",{3,200,4}},
      {"table",{82,6,255}},   {"chair",{3,70,204}},
      {"sofa",{255,102,11}},  {"car",{200,102,0}},
      {"ceiling",{80,120,120}},{"door",{51,255,8}},
      {"stairs",{0,224,255}}, {"mountain",{140,255,143}},
      {"fence",{6,184,255}},  {"sand",{20,150,160}},
      {"water",{250,230,61}}, {"person",{61,5,150}}
    };

    for (int i = 0; i < num_classes_; i++) {
      auto it = id2label.find(i);
      if (it == id2label.end()) continue;
      const auto & name = it->second;

      if (sem_colors.count(name))
        id2sem_bgr_[i] = sem_colors.at(name);

      if (safe_cls.count(name)) {
        id2trav_bgr_[i] = {0, 255, 0};
        safe_ids_.insert(i);
      } else if (risky_cls.count(name)) {
        id2trav_bgr_[i] = {255, 255, 0};
      } else {
        blocked_ids_.insert(i);
      }
    }
    RCLCPP_INFO(get_logger(), "Safe: %zu  Blocked: %zu classes",
                safe_ids_.size(), blocked_ids_.size());

    // ── CUDA warmup ───────────────────────────────────────────────────────
    RCLCPP_INFO(get_logger(), "Warming up CUDA...");
    {
      auto dummy = torch::zeros({1, 3, infer_h_, infer_w_},
        torch::TensorOptions().dtype(torch::kHalf).device(torch::kCUDA));
      torch::NoGradGuard ng;
      model_.forward({dummy});
      torch::cuda::synchronize();
    }
    RCLCPP_INFO(get_logger(), "Warmup done in %.2f s", elapsed_s(t0));

    // ── subscriptions ─────────────────────────────────────────────────────
    // Color image: realsense publishes BEST_EFFORT → use SensorDataQoS
    auto qos_be = rclcpp::SensorDataQoS();
    // Depth + camera_info: realsense publishes RELIABLE → must match
    auto qos_rel = rclcpp::QoS(10).reliable().durability_volatile();

    sub_color_ = create_subscription<sensor_msgs::msg::Image>(
      "/camera/camera/color/image_raw", qos_be,
      std::bind(&SegFormerNode::image_cb, this, std::placeholders::_1));
    sub_depth_ = create_subscription<sensor_msgs::msg::Image>(
      "/camera/camera/depth/image_rect_raw", qos_rel,
      std::bind(&SegFormerNode::depth_cb, this, std::placeholders::_1));
    sub_info_ = create_subscription<sensor_msgs::msg::CameraInfo>(
      "/camera/camera/depth/camera_info", qos_rel,
      std::bind(&SegFormerNode::info_cb, this, std::placeholders::_1));

    // ── publishers ────────────────────────────────────────────────────────
    pub_trav_     = create_publisher<sensor_msgs::msg::Image>("/fusion_segmentation/traversability", 10);
    pub_sem_      = create_publisher<sensor_msgs::msg::Image>("/fusion_segmentation/semantic",       10);
    pub_obstacle_ = create_publisher<sensor_msgs::msg::PointCloud2>("/semantic_obstacle_points",     10);
    pub_free_     = create_publisher<sensor_msgs::msg::PointCloud2>("/semantic_free_points",         10);

    // Debug costmap — OccupancyGrid in camera_link frame
    // Add as OccupancyGrid display in RViz, topic: /semantic_debug_costmap
    // 0 = free (safe), 100 = occupied (obstacle), -1 = unknown
    pub_debug_costmap_ = create_publisher<nav_msgs::msg::OccupancyGrid>(
      "/semantic_debug_costmap", 10);

    RCLCPP_INFO(get_logger(), "Node ready (%.2f s total startup)", elapsed_s(t0));
    RCLCPP_INFO(get_logger(), "Debug costmap: /semantic_debug_costmap (%.2fm res, %dx%d cells = %.0fx%.0fm)",
      costmap_res_, costmap_width_, costmap_height_,
      costmap_width_ * costmap_res_, costmap_height_ * costmap_res_);
  }

private:
  torch::jit::script::Module model_;
  int num_classes_{0};
  int infer_h_{320}, infer_w_{320};

  std::vector<cv::Vec3b> id2trav_bgr_, id2sem_bgr_;
  std::unordered_set<int> safe_ids_, blocked_ids_;

  cv::Mat depth_img_;
  std::array<double, 9> K_{};
  bool has_depth_{false}, has_K_{false};

  int frame_count_{0};
  double sum_pre_{0}, sum_inf_{0}, sum_post_{0}, sum_total_{0};

  // debug costmap params
  float costmap_res_;
  int   costmap_width_, costmap_height_;

  rclcpp::Subscription<sensor_msgs::msg::Image>::SharedPtr      sub_color_, sub_depth_;
  rclcpp::Subscription<sensor_msgs::msg::CameraInfo>::SharedPtr sub_info_;
  rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr         pub_trav_, pub_sem_;
  rclcpp::Publisher<sensor_msgs::msg::PointCloud2>::SharedPtr   pub_obstacle_, pub_free_;
  rclcpp::Publisher<nav_msgs::msg::OccupancyGrid>::SharedPtr    pub_debug_costmap_;

  // ── callbacks ─────────────────────────────────────────────────────────────
  void depth_cb(const sensor_msgs::msg::Image::SharedPtr msg)
  {
    auto cv_ptr = cv_bridge::toCvShare(msg, "16UC1");
    depth_img_  = cv_ptr->image.clone();
    has_depth_  = true;
  }

  void info_cb(const sensor_msgs::msg::CameraInfo::SharedPtr msg)
  {
    if (has_K_) return;
    K_ = msg->k;
    has_K_ = true;
  }

  // ── CLAHE ─────────────────────────────────────────────────────────────────
  cv::Mat preprocess(const cv::Mat & bgr)
  {
    cv::Mat lab;
    cv::cvtColor(bgr, lab, cv::COLOR_BGR2Lab);
    std::vector<cv::Mat> ch;
    cv::split(lab, ch);
    auto clahe = cv::createCLAHE(2.0, {8, 8});
    clahe->apply(ch[0], ch[0]);
    cv::merge(ch, lab);
    cv::Mat out;
    cv::cvtColor(lab, out, cv::COLOR_Lab2BGR);
    return out;
  }

  // ── inference ─────────────────────────────────────────────────────────────
  cv::Mat infer(const cv::Mat & bgr)
  {
    const int H = bgr.rows, W = bgr.cols;

    cv::Mat resized;
    cv::resize(bgr, resized, {infer_w_, infer_h_}, 0, 0, cv::INTER_LINEAR);
    cv::Mat rgb;
    cv::cvtColor(resized, rgb, cv::COLOR_BGR2RGB);
    rgb.convertTo(rgb, CV_32FC3, 1.0 / 255.0);

    std::vector<cv::Mat> chans(3);
    cv::split(rgb, chans);
    for (int c = 0; c < 3; c++)
      chans[c] = (chans[c] - MEAN[c]) / STD[c];
    cv::merge(chans, rgb);

    auto tensor = torch::from_blob(rgb.data, {infer_h_, infer_w_, 3}, torch::kFloat32)
                    .permute({2, 0, 1})
                    .unsqueeze(0)
                    .to(torch::kCUDA)
                    .to(torch::kHalf);

    torch::Tensor logits;
    {
      torch::NoGradGuard ng;
      logits = model_.forward({tensor}).toTensor();
    }

    auto up = torch::nn::functional::interpolate(
      logits.to(torch::kFloat32),
      torch::nn::functional::InterpolateFuncOptions()
        .size(std::vector<int64_t>{H, W})
        .mode(torch::kBilinear)
        .align_corners(false));

    torch::cuda::synchronize();

    auto seg = up.argmax(1).squeeze(0).to(torch::kInt32).cpu();
    return cv::Mat(H, W, CV_32SC1, seg.data_ptr<int32_t>()).clone();
  }

  // ── colorize ──────────────────────────────────────────────────────────────
  void colorize(const cv::Mat & seg, cv::Mat & sem_out, cv::Mat & trav_out)
  {
    const int H = seg.rows, W = seg.cols;
    sem_out  = cv::Mat(H, W, CV_8UC3);
    trav_out = cv::Mat(H, W, CV_8UC3);

    for (int r = 0; r < H; r++) {
      const int * row = seg.ptr<int>(r);
      cv::Vec3b * sr  = sem_out.ptr<cv::Vec3b>(r);
      cv::Vec3b * tr  = trav_out.ptr<cv::Vec3b>(r);
      for (int c = 0; c < W; c++) {
        int id = std::clamp(row[c], 0, num_classes_ - 1);
        sr[c]  = id2sem_bgr_[id];
        tr[c]  = id2trav_bgr_[id];
      }
    }

    double mean_red = 0;
    int top_rows = H / 5;
    for (int r = 0; r < top_rows; r++)
      for (int c = 0; c < W; c++)
        mean_red += trav_out.at<cv::Vec3b>(r, c)[2];
    mean_red /= top_rows * W;

    if (mean_red < 128)
      trav_out(cv::Rect(0, 0, W, H / 6)).setTo(cv::Vec3b(0, 0, 255));
  }

  // ── debug costmap ─────────────────────────────────────────────────────────
  // Builds a top-down OccupancyGrid from the same unprojected points.
  // Origin is at camera_link, X=forward, Y=left.
  // 100 = obstacle, 0 = free, -1 = unknown
  void publish_debug_costmap(
    const std::vector<std::array<float,3>> & obs_pts,
    const std::vector<std::array<float,3>> & free_pts,
    const rclcpp::Time & stamp)
  {
    nav_msgs::msg::OccupancyGrid grid;
    grid.header.stamp    = stamp;
    grid.header.frame_id = "base_link";  // same frame as pointclouds

    grid.info.resolution = costmap_res_;
    grid.info.width      = costmap_width_;
    grid.info.height     = costmap_height_;

    // Origin = bottom-left corner of the grid in base_link frame.
    // Camera is 0.53m forward of base_link, so shift grid origin back
    // so the camera sits in the centre of the grid horizontally.
    grid.info.origin.position.x = 0.53 - (costmap_width_  * costmap_res_ / 2.0);
    grid.info.origin.position.y =       -(costmap_height_ * costmap_res_ / 2.0);
    grid.info.origin.position.z = 0.0;
    grid.info.origin.orientation.w = 1.0;

    // Fill with unknown (-1)
    std::vector<int8_t> data(costmap_width_ * costmap_height_, -1);

    auto world_to_cell = [&](float x, float y, int & cx, int & cy) -> bool {
      // x = forward (camera X), y = left (camera Y)
      cx = static_cast<int>((x - grid.info.origin.position.x) / costmap_res_);
      cy = static_cast<int>((y - grid.info.origin.position.y) / costmap_res_);
      return cx >= 0 && cx < costmap_width_ && cy >= 0 && cy < costmap_height_;
    };

    // Mark free first (so obstacle overwrites if both land on same cell)
    for (auto & p : free_pts) {
      int cx, cy;
      if (world_to_cell(p[0], p[1], cx, cy)) {
        int idx = cy * costmap_width_ + cx;
        if (data[idx] == -1) data[idx] = 0;  // free
      }
    }

    // Mark obstacles (always overwrites free)
    for (auto & p : obs_pts) {
      int cx, cy;
      if (world_to_cell(p[0], p[1], cx, cy)) {
        int idx = cy * costmap_width_ + cx;
        data[idx] = 100;  // occupied
      }
    }

    grid.data = data;
    pub_debug_costmap_->publish(grid);
  }

  // ── pointclouds ───────────────────────────────────────────────────────────
  void publish_clouds(const cv::Mat & seg, const std_msgs::msg::Header & header)
  {
    const int dH = depth_img_.rows, dW = depth_img_.cols;

    cv::Mat seg_d;
    if (seg.rows != dH || seg.cols != dW)
      cv::resize(seg, seg_d, {dW, dH}, 0, 0, cv::INTER_NEAREST);
    else
      seg_d = seg;

    const float fx = (float)K_[0], cx = (float)K_[2];
    const float fy = (float)K_[4], cy = (float)K_[5];

    std::vector<std::array<float,3>> obs_pts, free_pts;
    obs_pts.reserve(50000);
    free_pts.reserve(50000);

    const int lower_start = dH / 2;

    for (int r = 0; r < dH; r++) {
      const uint16_t * drow = depth_img_.ptr<uint16_t>(r);
      const int      * srow = seg_d.ptr<int>(r);
      for (int c = 0; c < dW; c++) {
        float z = drow[c] * 0.001f;
        if (z < 0.3f || z > 8.0f) continue;

        float Xc = (c - cx) * z / fx;
        float Zc = z;

        // camera_link → base_link, Z=0 (flat ground plane)
        float xb =  Zc;
        float yb = -Xc;
        float zb =  0.0f;

        int id = std::clamp(srow[c], 0, num_classes_ - 1);

        if (blocked_ids_.count(id)) {
          obs_pts.push_back({xb, yb, zb});
        } else if (safe_ids_.count(id) && r >= lower_start) {
          free_pts.push_back({xb, yb, zb});
        }
      }
    }

    auto stamp = this->now();

    auto make_cloud = [&](const std::vector<std::array<float,3>> & pts)
    {
      sensor_msgs::msg::PointCloud2 cloud;
      cloud.header.stamp    = stamp;
      cloud.header.frame_id = "base_link";
      cloud.height = 1;
      cloud.width  = pts.size();
      cloud.is_dense = false;
      cloud.is_bigendian = false;

      sensor_msgs::PointCloud2Modifier mod(cloud);
      mod.setPointCloud2FieldsByString(1, "xyz");
      mod.resize(pts.size());

      sensor_msgs::PointCloud2Iterator<float> ix(cloud, "x");
      sensor_msgs::PointCloud2Iterator<float> iy(cloud, "y");
      sensor_msgs::PointCloud2Iterator<float> iz(cloud, "z");

      for (auto & p : pts) {
        *ix = p[0]; ++ix;
        *iy = p[1]; ++iy;
        *iz = p[2]; ++iz;
      }
      return cloud;
    };

    if (!obs_pts.empty())  pub_obstacle_->publish(make_cloud(obs_pts));
    if (!free_pts.empty()) pub_free_->publish(make_cloud(free_pts));

    // Publish debug costmap every frame
    publish_debug_costmap(obs_pts, free_pts, stamp);
  }

  // ── main callback ─────────────────────────────────────────────────────────
  void image_cb(const sensor_msgs::msg::Image::SharedPtr msg)
  {
    auto t_total = now_tp();

    auto t0 = now_tp();
    auto cv_ptr = cv_bridge::toCvShare(msg, "bgr8");
    cv::Mat img = preprocess(cv_ptr->image);
    double t_pre = elapsed_s(t0);

    t0 = now_tp();
    cv::Mat seg = infer(img);
    double t_inf = elapsed_s(t0);

    t0 = now_tp();
    cv::Mat sem, trav;
    colorize(seg, sem, trav);

    auto pub_img = [&](cv::Mat & m,
                       rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr & pub)
    {
      auto out = cv_bridge::CvImage(msg->header, "bgr8", m).toImageMsg();
      pub->publish(*out);
    };
    pub_img(sem,  pub_sem_);
    pub_img(trav, pub_trav_);
    double t_post = elapsed_s(t0);

    if (has_depth_ && has_K_)
      publish_clouds(seg, msg->header);

    double t_tot = elapsed_s(t_total);
    sum_pre_ += t_pre; sum_inf_ += t_inf;
    sum_post_ += t_post; sum_total_ += t_tot;
    frame_count_++;

    if (frame_count_ % 10 == 0) {
      double n = 10.0;
      RCLCPP_INFO(get_logger(),
        "Frame %4d | Pre: %5.1fms | Inf: %5.1fms | Post: %5.1fms | Total: %5.1fms (%.1f FPS)",
        frame_count_,
        sum_pre_   / n * 1000,
        sum_inf_   / n * 1000,
        sum_post_  / n * 1000,
        sum_total_ / n * 1000,
        n / sum_total_);
      sum_pre_ = sum_inf_ = sum_post_ = sum_total_ = 0;
    }
  }
};

int main(int argc, char ** argv)
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<SegFormerNode>());
  rclcpp::shutdown();
  return 0;
}