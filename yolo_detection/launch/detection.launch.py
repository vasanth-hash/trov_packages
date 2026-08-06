from launch import LaunchDescription
from launch_ros.actions import Node
from launch.actions import IncludeLaunchDescription
from launch.launch_description_sources import PythonLaunchDescriptionSource
from ament_index_python.packages import get_package_share_directory
import os

def generate_launch_description():

    realsense_launch = IncludeLaunchDescription(
        PythonLaunchDescriptionSource([
            os.path.join(get_package_share_directory('realsense2_camera'), 'launch', 'rs_launch.py')
        ]),
        launch_arguments={
            'rgb_camera.profile': '640x480x15',
            'depth_module.profile': '640x480x15',
            'enable_depth': 'true',
            'enable_color': 'true',
            'pointcloud.enable': 'false',
        }.items()
    )

    yolo_node = Node(
        package='yolo_detection',
        executable='yolo_node',
        name='yolo_detection_node',
        output='screen',
        parameters=[{
            'model': 'yolov8n.pt',
            'device': '0',
            'confidence': 0.5,
        }]
    )

    foxglove_bridge = Node(
        package='foxglove_bridge',
        executable='foxglove_bridge',
        name='foxglove_bridge',
        output='screen',
        parameters=[{
            'port': 8765,
            'address': '0.0.0.0',  # accept connections from any IP (your laptop)
            'tls': False,
            'topic_whitelist': ['.*'],  # stream all topics
            'max_qos_depth': 1,         # low latency — drop old frames, keep newest
        }]
    )

    return LaunchDescription([
        realsense_launch,
        yolo_node,
        foxglove_bridge,
    ])
