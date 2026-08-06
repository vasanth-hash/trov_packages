import os
from ament_index_python.packages import get_package_share_directory
from launch import LaunchDescription
from launch_ros.actions import Node


def generate_launch_description():
    cfg = os.path.join(
        get_package_share_directory('pcd_to_grid'), 'config', 'pcd_to_grid.yaml'
    )
    return LaunchDescription([
        Node(
            package='pcd_to_grid',
            executable='pcd_to_grid_node',
            name='pcd_to_grid',
            output='screen',
            parameters=[cfg],
        )
    ])