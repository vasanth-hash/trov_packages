// pcd_to_grid_node.cpp
//
// Converts a 3D point-cloud map (.pcd) into a 2D nav_msgs/OccupancyGrid by
// slicing a height band and projecting it onto the XY plane. Writes a
// map_server-compatible .pgm + .yaml (same artifacts slam_toolbox/map_saver
// produce indoors) AND publishes the grid on a latched topic for RViz/UI.
//
// Localization is unaffected — lidar_localization_ros2 keeps registering the
// raw points. This grid is purely for Nav2 planning + 2D display + init-pose.
//
// One-shot on startup (convert_on_startup), and re-runnable via the
// /convert_map service (std_srvs/Empty) — same service type as lidarslam's
// /map_save, so the two can be chained.

#include <rclcpp/rclcpp.hpp>
#include <nav_msgs/msg/occupancy_grid.hpp>
#include <std_srvs/srv/empty.hpp>

#include <pcl/point_types.h>
#include <pcl/point_cloud.h>
#include <pcl/io/pcd_io.h>
#include <pcl/filters/passthrough.h>
#include <pcl/common/common.h>   // getMinMax3D
#include <pcl/segmentation/sac_segmentation.h>
#include <pcl/ModelCoefficients.h>
#include <pcl/sample_consensus/method_types.h>
#include <pcl/sample_consensus/model_types.h>
#include <Eigen/Core>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using std::placeholders::_1;
using std::placeholders::_2;

class PcdToGrid : public rclcpp::Node
{
public:
  PcdToGrid() : Node("pcd_to_grid")
  {
    // ── Parameters ──────────────────────────────────────────────────────────
    pcd_path_            = declare_parameter<std::string>("pcd_path", "/data/trov_ws/pcd_maps/map_outdoor.pcd");
    output_dir_          = declare_parameter<std::string>("output_dir", "");   // "" => folder of the pcd
    map_name_            = declare_parameter<std::string>("map_name", "");      // "" => pcd filename stem
    resolution_          = declare_parameter<double>("resolution", 0.10);
    z_min_               = declare_parameter<double>("z_min", 0.2);
    z_max_               = declare_parameter<double>("z_max", 2.0);
    remove_ground_          = declare_parameter<bool>("remove_ground", false);
    ground_distance_thresh_ = declare_parameter<double>("ground_distance_thresh", 0.15);
    ground_max_angle_deg_   = declare_parameter<double>("ground_max_angle_deg", 15.0);
    min_points_per_cell_ = declare_parameter<int>("min_points_per_cell", 1);
    padding_cells_       = declare_parameter<int>("padding_cells", 2);
    frame_id_            = declare_parameter<std::string>("frame_id", "map");
    unknown_value_       = declare_parameter<int>("unknown_value", 0);          // empty cell: 0=free, -1=unknown
    occupied_thresh_     = declare_parameter<double>("occupied_thresh", 0.65);
    free_thresh_         = declare_parameter<double>("free_thresh", 0.196);
    map_topic_           = declare_parameter<std::string>("map_topic", "/outdoor_map");
    publish_grid_        = declare_parameter<bool>("publish_grid", true);
    const bool convert_on_startup = declare_parameter<bool>("convert_on_startup", true);

    // Latched (transient-local) so RViz / the UI receive the grid even if they
    // subscribe after it was published.
    rclcpp::QoS qos(1);
    qos.transient_local();
    grid_pub_ = create_publisher<nav_msgs::msg::OccupancyGrid>(map_topic_, qos);

    srv_ = create_service<std_srvs::srv::Empty>(
      "convert_map", std::bind(&PcdToGrid::onConvertSrv, this, _1, _2));

    RCLCPP_INFO(get_logger(), "pcd_to_grid ready — service: /convert_map");
    if (convert_on_startup) {
      convert();
    }
  }

private:
  void onConvertSrv(const std::shared_ptr<std_srvs::srv::Empty::Request>,
                    std::shared_ptr<std_srvs::srv::Empty::Response>)
  {
    RCLCPP_INFO(get_logger(), "[/convert_map] triggered");
    convert();
  }

  // Re-read the tunable params so `ros2 param set ...` + /convert_map re-runs
  // pick up changes without a restart (handy while dialling in the z-band).
  void refreshParams()
  {
    get_parameter("pcd_path", pcd_path_);
    get_parameter("output_dir", output_dir_);
    get_parameter("map_name", map_name_);
    get_parameter("resolution", resolution_);
    get_parameter("z_min", z_min_);
    get_parameter("z_max", z_max_);
    get_parameter("remove_ground", remove_ground_);
    get_parameter("ground_distance_thresh", ground_distance_thresh_);
    get_parameter("ground_max_angle_deg", ground_max_angle_deg_);
    get_parameter("min_points_per_cell", min_points_per_cell_);
    get_parameter("padding_cells", padding_cells_);
    get_parameter("unknown_value", unknown_value_);
    get_parameter("occupied_thresh", occupied_thresh_);
    get_parameter("free_thresh", free_thresh_);
  }

  // RANSAC-fit the dominant near-horizontal plane (the ground), orient its
  // normal upward, then keep only points whose height ABOVE that plane lies in
  // [z_min, z_max]. This makes the band follow a sloped surface instead of a
  // flat cutoff. Returns false if no ground plane is found (caller then falls
  // back to the flat z-band).
  bool extractAboveGround(const pcl::PointCloud<pcl::PointXYZ>::Ptr & cloud,
                          pcl::PointCloud<pcl::PointXYZ>::Ptr & out)
  {
    pcl::SACSegmentation<pcl::PointXYZ> seg;
    seg.setOptimizeCoefficients(true);
    seg.setModelType(pcl::SACMODEL_PERPENDICULAR_PLANE);   // plane whose normal ~= Z (horizontal)
    seg.setMethodType(pcl::SAC_RANSAC);
    seg.setAxis(Eigen::Vector3f(0.0f, 0.0f, 1.0f));
    seg.setEpsAngle(ground_max_angle_deg_ * M_PI / 180.0); // how far from horizontal is still "ground"
    seg.setDistanceThreshold(ground_distance_thresh_);     // inlier band thickness [m]
    seg.setMaxIterations(200);
    seg.setInputCloud(cloud);

    pcl::ModelCoefficients coef;
    pcl::PointIndices inliers;
    seg.segment(inliers, coef);

    if (inliers.indices.empty() || coef.values.size() < 4) {
      RCLCPP_WARN(get_logger(),
        "remove_ground: no ground plane found (try a larger ground_max_angle_deg or "
        "ground_distance_thresh) — falling back to flat z-band.");
      return false;
    }

    // Normalise the plane and orient the normal upward so height>0 means "above ground".
    double a = coef.values[0], b = coef.values[1], c = coef.values[2], d = coef.values[3];
    const double norm = std::sqrt(a * a + b * b + c * c);
    if (norm < 1e-9) return false;
    a /= norm; b /= norm; c /= norm; d /= norm;
    if (c < 0.0) { a = -a; b = -b; c = -c; d = -d; }

    out->clear();
    out->reserve(cloud->size());
    for (const auto & p : cloud->points) {
      const double h = a * p.x + b * p.y + c * p.z + d;   // signed height above the ground plane
      if (h >= z_min_ && h <= z_max_) out->push_back(p);
    }
    RCLCPP_INFO(get_logger(),
      "remove_ground: ground plane [%.3f %.3f %.3f %.3f], %zu ground pts removed; "
      "kept %zu pts at height-above-ground [%.2f, %.2f] m",
      a, b, c, d, inliers.indices.size(), out->size(), z_min_, z_max_);
    return !out->empty();
  }

  void convert()
  {
    refreshParams();

    // ── 1. Load ─────────────────────────────────────────────────────────────
    pcl::PointCloud<pcl::PointXYZ>::Ptr cloud(new pcl::PointCloud<pcl::PointXYZ>());
    if (pcl::io::loadPCDFile<pcl::PointXYZ>(pcd_path_, *cloud) < 0 || cloud->empty()) {
      RCLCPP_ERROR(get_logger(), "Failed to load PCD (or it is empty): %s", pcd_path_.c_str());
      return;
    }
    RCLCPP_INFO(get_logger(), "Loaded %zu points from %s", cloud->size(), pcd_path_.c_str());

    // ── 2. Report full bounds (so you can pick a sane z-band) ───────────────
    pcl::PointXYZ mn, mx;
    pcl::getMinMax3D(*cloud, mn, mx);
    RCLCPP_INFO(get_logger(),
      "Cloud bounds  X[%.2f, %.2f]  Y[%.2f, %.2f]  Z[%.2f, %.2f]",
      mn.x, mx.x, mn.y, mx.y, mn.z, mx.z);
    RCLCPP_INFO(get_logger(),
      ">>> Using z-band [%.2f, %.2f]. If obstacles are missing or the ground "
      "shows up, set z_min/z_max inside the Z range above and re-run.",
      z_min_, z_max_);

    // ── 3. Extract the obstacle slice ───────────────────────────────────────
    pcl::PointCloud<pcl::PointXYZ>::Ptr band(new pcl::PointCloud<pcl::PointXYZ>());
    bool ground_ok = false;
    if (remove_ground_) {
      // z_min/z_max are interpreted as height ABOVE the detected ground.
      ground_ok = extractAboveGround(cloud, band);
    }
    if (!remove_ground_ || !ground_ok) {
      // Flat z-band in the map frame (z_min/z_max measured from map z=0).
      pcl::PassThrough<pcl::PointXYZ> pass;
      pass.setInputCloud(cloud);
      pass.setFilterFieldName("z");
      pass.setFilterLimits(static_cast<float>(z_min_), static_cast<float>(z_max_));
      pass.filter(*band);
      RCLCPP_INFO(get_logger(), "Flat z-band [%.2f, %.2f] (map frame): %zu points",
                  z_min_, z_max_, band->size());
    }
    if (band->empty()) {
      RCLCPP_ERROR(get_logger(), "No points survived filtering — adjust z_min/z_max and retry.");
      return;
    }

    // ── 4. Grid geometry from the banded XY extent ──────────────────────────
    pcl::PointXYZ bmn, bmx;
    pcl::getMinMax3D(*band, bmn, bmx);
    const double pad = static_cast<double>(padding_cells_) * resolution_;
    const double origin_x = bmn.x - pad;
    const double origin_y = bmn.y - pad;
    const int width  = static_cast<int>(std::ceil((bmx.x - bmn.x + 2.0 * pad) / resolution_)) + 1;
    const int height = static_cast<int>(std::ceil((bmx.y - bmn.y + 2.0 * pad) / resolution_)) + 1;
    if (width <= 0 || height <= 0 ||
        static_cast<long>(width) * static_cast<long>(height) > 400000000L) {
      RCLCPP_ERROR(get_logger(), "Unreasonable grid size %d x %d — check resolution/bounds.", width, height);
      return;
    }
    RCLCPP_INFO(get_logger(), "Grid: %d x %d cells @ %.3f m/cell  origin(%.2f, %.2f)",
                width, height, resolution_, origin_x, origin_y);

    // ── 5. Count points per cell, then threshold to occupied/empty ──────────
    const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<int> counts(n, 0);
    for (const auto & p : band->points) {
      const int col = static_cast<int>((p.x - origin_x) / resolution_);
      const int row = static_cast<int>((p.y - origin_y) / resolution_);
      if (col < 0 || col >= width || row < 0 || row >= height) continue;
      counts[static_cast<size_t>(row) * width + col]++;
    }

    std::vector<int8_t> data(n, static_cast<int8_t>(unknown_value_));
    size_t occ = 0;
    for (size_t i = 0; i < n; ++i) {
      if (counts[i] >= min_points_per_cell_) { data[i] = 100; ++occ; }
    }
    RCLCPP_INFO(get_logger(), "Occupied cells: %zu / %zu (%.2f%%)",
                occ, n, 100.0 * static_cast<double>(occ) / static_cast<double>(n));

    // ── 6. Publish OccupancyGrid (latched) ──────────────────────────────────
    nav_msgs::msg::OccupancyGrid grid;
    grid.header.frame_id       = frame_id_;
    grid.header.stamp          = now();
    grid.info.resolution       = static_cast<float>(resolution_);
    grid.info.width            = static_cast<uint32_t>(width);
    grid.info.height           = static_cast<uint32_t>(height);
    grid.info.origin.position.x = origin_x;
    grid.info.origin.position.y = origin_y;
    grid.info.origin.position.z = 0.0;
    grid.info.origin.orientation.w = 1.0;
    grid.data = data;
    if (publish_grid_) {
      grid_pub_->publish(grid);
      RCLCPP_INFO(get_logger(), "Published OccupancyGrid on %s (latched)", map_topic_.c_str());
    }

    // ── 7. Write .pgm + .yaml (map_server format) ───────────────────────────
    writeMapFiles(width, height, origin_x, origin_y, data);
  }

  void writeMapFiles(int width, int height, double origin_x, double origin_y,
                     const std::vector<int8_t> & data)
  {
    namespace fs = std::filesystem;
    const fs::path pcd(pcd_path_);
    const std::string stem = map_name_.empty() ? pcd.stem().string() : map_name_;
    const fs::path outdir  = output_dir_.empty() ? pcd.parent_path() : fs::path(output_dir_);
    std::error_code ec;
    fs::create_directories(outdir, ec);
    const fs::path pgm_path  = outdir / (stem + ".pgm");
    const fs::path yaml_path = outdir / (stem + ".yaml");

    // PGM (P5 binary). Image row 0 is the TOP (max y); grid row 0 is the
    // BOTTOM (min y / origin) — so flip vertically while writing.
    std::ofstream pgm(pgm_path, std::ios::binary);
    if (!pgm) { RCLCPP_ERROR(get_logger(), "Cannot write %s", pgm_path.c_str()); return; }
    pgm << "P5\n" << width << " " << height << "\n255\n";
    for (int img_row = 0; img_row < height; ++img_row) {
      const int grid_row = height - 1 - img_row;
      for (int col = 0; col < width; ++col) {
        const int8_t v = data[static_cast<size_t>(grid_row) * width + col];
        unsigned char px;
        if      (v == 100) px = 0;    // occupied → black
        else if (v == 0)   px = 254;  // free     → white
        else               px = 205;  // unknown  → grey
        pgm.put(static_cast<char>(px));
      }
    }
    pgm.close();

    std::ofstream yaml(yaml_path);
    if (!yaml) { RCLCPP_ERROR(get_logger(), "Cannot write %s", yaml_path.c_str()); return; }
    yaml << "image: " << stem << ".pgm\n";
    yaml << "mode: trinary\n";
    yaml << "resolution: " << resolution_ << "\n";
    yaml << "origin: [" << origin_x << ", " << origin_y << ", 0.0]\n";
    yaml << "negate: 0\n";
    yaml << "occupied_thresh: " << occupied_thresh_ << "\n";
    yaml << "free_thresh: " << free_thresh_ << "\n";
    yaml.close();

    RCLCPP_INFO(get_logger(), "Wrote %s", pgm_path.c_str());
    RCLCPP_INFO(get_logger(), "Wrote %s", yaml_path.c_str());
  }

  // ── params / state ────────────────────────────────────────────────────────
  std::string pcd_path_, output_dir_, map_name_, frame_id_, map_topic_;
  double resolution_, z_min_, z_max_, occupied_thresh_, free_thresh_;
  double ground_distance_thresh_, ground_max_angle_deg_;
  int min_points_per_cell_, padding_cells_, unknown_value_;
  bool publish_grid_, remove_ground_;

  rclcpp::Publisher<nav_msgs::msg::OccupancyGrid>::SharedPtr grid_pub_;
  rclcpp::Service<std_srvs::srv::Empty>::SharedPtr srv_;
};

int main(int argc, char ** argv)
{
  rclcpp::init(argc, argv);
  rclcpp::spin(std::make_shared<PcdToGrid>());
  rclcpp::shutdown();
  return 0;
}