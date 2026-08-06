#!/usr/bin/env python3

import rclpy
from rclpy.node import Node
from sensor_msgs.msg import Image
from std_msgs.msg import String
from cv_bridge import CvBridge
import cv2
import json
import numpy as np
from ultralytics import YOLO


class YoloDetectionNode(Node):
    def __init__(self):
        super().__init__('yolo_detection_node')

        # --- Parameters (can be overridden from launch file) ---
        self.declare_parameter('model', 'yolov8n.pt')
        self.declare_parameter('device', '0')          # '0' = GPU 0
        self.declare_parameter('confidence', 0.5)
        self.declare_parameter('input_topic', '/camera/camera/color/image_raw')
        self.declare_parameter('output_image_topic', '/yolo/annotated_image')
        self.declare_parameter('output_detections_topic', '/yolo/detections')

        model_path = self.get_parameter('model').value
        self.device = self.get_parameter('device').value
        self.conf = self.get_parameter('confidence').value
        input_topic = self.get_parameter('input_topic').value
        output_img_topic = self.get_parameter('output_image_topic').value
        output_det_topic = self.get_parameter('output_detections_topic').value

        # --- Load YOLO model ---
        self.get_logger().info(f'Loading YOLO model: {model_path} on device: {self.device}')
        self.model = YOLO(model_path)

        # Warmup — run one dummy inference so first real frame is fast
        import torch
        if torch.cuda.is_available():
            dummy = np.zeros((480, 640, 3), dtype='uint8')
            self.model(dummy, device=int(self.device), verbose=False)
            self.get_logger().info('GPU warmup complete')

        # --- cv_bridge converts ROS Image <-> OpenCV ---
        self.bridge = CvBridge()

        # --- Subscriber: raw camera image ---
        self.sub = self.create_subscription(
            Image,
            input_topic,
            self.image_callback,
            10  # QoS queue depth
        )

        # --- Publishers ---
        self.pub_image = self.create_publisher(Image, output_img_topic, 10)
        self.pub_detections = self.create_publisher(String, output_det_topic, 10)

        self.get_logger().info(f'Subscribed to: {input_topic}')
        self.get_logger().info(f'Publishing annotated image to: {output_img_topic}')
        self.get_logger().info(f'Publishing detections JSON to: {output_det_topic}')
        self.get_logger().info('YoloDetectionNode ready!')

    def image_callback(self, msg: Image):
        # Step 1: Convert ROS Image message → OpenCV numpy array (BGR)
        # cv_bridge handles all the encoding details (rgb8, bgr8, etc.)
        frame = self.bridge.imgmsg_to_cv2(msg, desired_encoding='bgr8')

        # Step 2: Run YOLO inference on GPU
        results = self.model(
            frame,
            device=int(self.device),
            conf=self.conf,
            verbose=False
        )

        # Step 3: Extract detections into a clean list
        detections = []
        result = results[0]  # batch size 1, so first result

        for box in result.boxes:
            cls_id = int(box.cls[0])
            label = self.model.names[cls_id]
            confidence = float(box.conf[0])
            x1, y1, x2, y2 = [int(v) for v in box.xyxy[0]]

            detections.append({
                'label': label,
                'confidence': round(confidence, 3),
                'bbox': [x1, y1, x2, y2]
            })

        # Step 4: Draw bounding boxes on the frame
        annotated = result.plot()  # YOLO's built-in drawing (boxes + labels)

        # Step 5: Publish annotated image
        # Convert back OpenCV → ROS Image message
        annotated_msg = self.bridge.cv2_to_imgmsg(annotated, encoding='bgr8')
        annotated_msg.header = msg.header  # preserve original timestamp
        self.pub_image.publish(annotated_msg)

        # Step 6: Publish detections as JSON string
        det_msg = String()
        det_msg.data = json.dumps(detections)
        self.pub_detections.publish(det_msg)

        # Log every 30 frames so you can see it's working
        if len(detections) > 0:
            labels = [d['label'] for d in detections]
            self.get_logger().info(
                f'Detected: {labels} | Inference: {result.speed["inference"]:.1f}ms',
                throttle_duration_sec=1.0  # max 1 log per second
            )


def main(args=None):
    rclpy.init(args=args)
    node = YoloDetectionNode()
    try:
        rclpy.spin(node)
    except KeyboardInterrupt:
        pass
    finally:
        node.destroy_node()
        rclpy.shutdown()


if __name__ == '__main__':
    main()
