cmake_minimum_required(VERSION 3.8)
project(line_follower)

if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17)
endif()

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(sensor_msgs REQUIRED)
find_package(geometry_msgs REQUIRED)
find_package(visualization_msgs REQUIRED)
find_package(cv_bridge REQUIRED)
find_package(image_geometry REQUIRED)
find_package(message_filters REQUIRED)

# If you built a separate CUDA-enabled OpenCV (e.g. into /opt/opencv_cuda to avoid
# touching the apt-managed system OpenCV), point this package at it explicitly:
#   colcon build --packages-select line_follower_cpp --cmake-args -DOpenCV_DIR=/opt/opencv_cuda/lib/cmake/opencv4
# Without that flag, this falls back to find_package's normal system search (the apt OpenCV).
find_package(OpenCV REQUIRED)

if(OpenCV_CUDA_VERSION)
  message(STATUS "OpenCV built with CUDA support (${OpenCV_CUDA_VERSION}) -- enabling GPU mask pipeline")
  add_compile_definitions(HAVE_OPENCV_CUDA)
else()
  message(WARNING "OpenCV was NOT built with CUDA support -- falling back to CPU mask pipeline. "
                   "Rebuild/replace your OpenCV with a CUDA-enabled build (e.g. JetPack's OpenCV or "
                   "building opencv+opencv_contrib with -D WITH_CUDA=ON) to use the GPU path.")
endif()

# ---- Control node: vision -> PID -> /cmd_vel at a fixed 60Hz loop rate ----
add_executable(line_follower_node src/line_follower_node.cpp)
ament_target_dependencies(line_follower_node
  rclcpp sensor_msgs geometry_msgs
)
target_link_libraries(line_follower_node ${OpenCV_LIBRARIES})

# ---- Marker node: vision + depth -> RViz MarkerArray (visualization only) ----
add_executable(red_mask_marker_node src/red_mask_marker_node.cpp)
ament_target_dependencies(red_mask_marker_node
  rclcpp sensor_msgs visualization_msgs cv_bridge image_geometry message_filters
)
target_link_libraries(red_mask_marker_node ${OpenCV_LIBRARIES})

add_executable(aruco_station_detector src/aruco_station_detector.cpp)
ament_target_dependencies(aruco_station_detector
rclcpp sensor_msgs std_msgs geometry_msgs
)
target_link_libraries(aruco_station_detector ${OpenCV_LIBRARIES})

install(PROGRAMS
  scripts/aruco_station_detector.py
  DESTINATION lib/${PROJECT_NAME}
)

install(TARGETS
  line_follower_node
  red_mask_marker_node
  #aruco_station_detector
  DESTINATION lib/${PROJECT_NAME}
)

ament_package()