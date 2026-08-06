cmake_minimum_required(VERSION 3.8)
project(pcd_to_grid)

if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17)
endif()
if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(nav_msgs REQUIRED)
find_package(std_srvs REQUIRED)
find_package(PCL REQUIRED COMPONENTS common io filters segmentation sample_consensus)

add_executable(pcd_to_grid_node src/pcd_to_grid.cpp)
target_include_directories(pcd_to_grid_node PRIVATE ${PCL_INCLUDE_DIRS})
target_compile_definitions(pcd_to_grid_node PRIVATE ${PCL_DEFINITIONS})
target_link_libraries(pcd_to_grid_node ${PCL_LIBRARIES})
ament_target_dependencies(pcd_to_grid_node rclcpp nav_msgs std_srvs)

install(TARGETS pcd_to_grid_node
  DESTINATION lib/${PROJECT_NAME})

install(DIRECTORY config launch
  DESTINATION share/${PROJECT_NAME})

ament_package()