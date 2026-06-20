cmake_minimum_required(VERSION 3.16)
project(segformer_cpp)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_BUILD_TYPE Release)
add_compile_options(-O3 -march=native -ffast-math)

set(TORCH_CMAKE_PREFIX "/usr/local/lib/python3.10/dist-packages/torch/share/cmake")
list(PREPEND CMAKE_PREFIX_PATH "${TORCH_CMAKE_PREFIX}")
find_package(Torch REQUIRED
  HINTS "${TORCH_CMAKE_PREFIX}/Torch"
  NO_DEFAULT_PATH)

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(sensor_msgs REQUIRED)
find_package(std_msgs REQUIRED)
find_package(cv_bridge REQUIRED)
find_package(nav_msgs REQUIRED)
find_package(OpenCV REQUIRED)

add_executable(segformer_node segformer_node.cpp)

target_include_directories(segformer_node PRIVATE
  ${TORCH_INCLUDE_DIRS}
  ${OpenCV_INCLUDE_DIRS}
)

target_link_libraries(segformer_node
  ${TORCH_LIBRARIES}
  ${OpenCV_LIBS}
)

ament_target_dependencies(segformer_node
  nav_msgs
  rclcpp sensor_msgs std_msgs cv_bridge)

# ── Force runtime to use PyTorch's own libs, not the broken system ones ────────
set_target_properties(segformer_node PROPERTIES
  INSTALL_RPATH "/usr/local/lib/python3.10/dist-packages/torch/lib"
  BUILD_WITH_INSTALL_RPATH TRUE
  BUILD_RPATH_USE_ORIGIN TRUE
)

install(TARGETS segformer_node DESTINATION lib/${PROJECT_NAME})
ament_package()