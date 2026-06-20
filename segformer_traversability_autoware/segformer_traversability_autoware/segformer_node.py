#!/usr/bin/env python3
# segformer_node.py
import cv2, torch, numpy as np, rclpy, os, warnings, time
from rclpy.node import Node
from sensor_msgs.msg import Image, CameraInfo, PointCloud2
from cv_bridge import CvBridge
from transformers import SegformerImageProcessor, SegformerForSemanticSegmentation
import sensor_msgs_py.point_cloud2 as pc2
from std_msgs.msg import Header

# Suppress warnings
warnings.filterwarnings('ignore', category=FutureWarning)
warnings.filterwarnings('ignore', category=UserWarning)

# CUDA optimizations
os.environ['CUDA_MODULE_LOADING'] = 'LAZY'
os.environ['PYTORCH_CUDA_ALLOC_CONF'] = 'max_split_size_mb:512'
torch.backends.cudnn.benchmark = True
torch.set_float32_matmul_precision("high")


class SegFormerTraversability(Node):
    def __init__(self):
        super().__init__("segformer_traversability")

        # ---- Parameters ----
        #self.seg_infer_size = (512, 512)
        self.seg_infer_size = (320, 320) # safe for traversibility and safe for the computation(power mode - 30W) 
        self.bridge = CvBridge()
        self.device = "cuda" if torch.cuda.is_available() else "cpu"
        self.fp16 = (self.device == "cuda")

        # ---- Performance Tracking ----
        self.frame_count = 0
        self.inference_times = []
        self.preprocess_times = []
        self.postprocess_times = []
        self.total_times = []
        self.first_frame_time = None
        self.startup_time = time.time()

        # ---- Depth + Camera state ----
        self.depth_img = None
        self.camera_K  = None

        # ---- Load SegFormer Model ----
        self.get_logger().info("⏳ Loading SegFormer model...")
        model_start = time.time()

        model_dir = "/home/nvidia/segimage/models/segformer-b5-ade"

        self.feature_extractor = SegformerImageProcessor.from_pretrained(
            model_dir, do_resize=False, do_normalize=True
        )

        self.model = SegformerForSemanticSegmentation.from_pretrained(
            model_dir,
            ignore_mismatched_sizes=True,
            low_cpu_mem_usage=True,
        ).to(self.device, torch.float16 if self.fp16 else torch.float32).eval()

        model_load_time = time.time() - model_start
        self.get_logger().info(f"✅ Model loaded in {model_load_time:.2f}s")

        id2label = self.model.config.id2label
        self.num_classes = max(id2label.keys()) + 1
        self.get_logger().info(f"✅ {self.num_classes} classes loaded")

        # ---- Traversability Color Mapping ----
        self.trav_colors = {
            "safe":    (0, 255, 0),
            "risky":   (0, 255, 255),
            "blocked": (0, 0, 255)
        }

        safe_classes = {
            "road", "path", "sidewalk", "earth", "ground", "dirt road",
            "gravel", "sand", "grass", "field", "land", "runway",
            "floor", "floor tile", "tile", "carpet", "mat", "rug"
        }

        risky_classes = {
            "stairs", "step", "ramp", "hill", "rock", "mountain",
            "plant", "vegetation", "bush", "flower",
            "sofa", "chair", "table", "bed", "desk", "bench",
            "couch", "armchair", "cabinet", "countertop"
        }

        semantic_colors = {
            "floor":    (200, 200, 200), "road":     (140, 140, 140),
            "grass":    (4, 250, 7),     "path":     (255, 31, 0),
            "wall":     (120, 120, 120), "building": (180, 120, 120),
            "sky":      (6, 230, 230),   "tree":     (4, 200, 3),
            "table":    (255, 6, 82),    "chair":    (204, 70, 3),
            "sofa":     (11, 102, 255),  "car":      (0, 102, 200),
            "ceiling":  (120, 120, 80),  "door":     (8, 255, 51),
            "stairs":   (255, 224, 0),   "mountain": (143, 255, 140),
            "fence":    (255, 184, 6),   "sand":     (160, 150, 20),
            "water":    (61, 230, 250),  "person":   (150, 5, 61)
        }

        # Build lookup tables
        self.id2semantic = np.zeros((self.num_classes, 3), dtype=np.uint8)
        self.id2trav     = np.zeros((self.num_classes, 3), dtype=np.uint8)
        default_color    = np.array([180, 180, 180], dtype=np.uint8)

        for i in range(self.num_classes):
            name = id2label[i]
            self.id2semantic[i] = semantic_colors.get(name, default_color)

            if name in safe_classes:
                self.id2trav[i] = self.trav_colors["safe"]
            elif name in risky_classes:
                self.id2trav[i] = self.trav_colors["risky"]
            else:
                self.id2trav[i] = self.trav_colors["blocked"]

        # Build blocked class ID set — these mark obstacles in costmap
        self.blocked_ids = set(
            i for i, name in id2label.items()
            if name not in safe_classes and name not in risky_classes
        )

        # Build safe class ID set — these clear false obstacles (slopes etc)
        self.safe_ids = set(
            i for i, name in id2label.items()
            if name in safe_classes
        )

        self.get_logger().info(f"✅ Blocked class IDs: {len(self.blocked_ids)} classes will mark as obstacles")
        self.get_logger().info(f"✅ Safe class IDs:    {len(self.safe_ids)} classes will clear false obstacles")

        # ---- Warmup CUDA kernels ----
        self.get_logger().info("⏳ Warming up CUDA kernels...")
        warmup_start = time.time()

        dummy = np.zeros((720, 1280, 3), dtype=np.uint8)
        dummy_resized = cv2.resize(dummy, self.seg_infer_size)
        inputs = self.feature_extractor(images=dummy_resized, return_tensors="pt")
        inputs = {k: v.to(self.device) for k, v in inputs.items()}

        with torch.no_grad():
            if self.fp16:
                with torch.amp.autocast('cuda', dtype=torch.float16):
                    _ = self.model(**inputs).logits
            else:
                _ = self.model(**inputs).logits

        if self.device == "cuda":
            torch.cuda.synchronize()

        warmup_time = time.time() - warmup_start
        self.get_logger().info(f"✅ Warmup completed in {warmup_time:.2f}s")

        # ---- ROS2 Subscriptions ----
        self.create_subscription(Image,      '/camera/camera/color/image_raw',      self.image_callback, 10)
        self.create_subscription(Image,      '/camera/camera/depth/image_rect_raw', self.depth_cb,       10)
        self.create_subscription(CameraInfo, '/camera/camera/color/camera_info',    self.caminfo_cb,     10)

        # ---- ROS2 Publishers ----
        self.trav_pub           = self.create_publisher(Image,        '/fusion_segmentation/traversability', 10)
        self.semantic_pub       = self.create_publisher(Image,        '/fusion_segmentation/semantic',       10)
        self.obstacle_cloud_pub = self.create_publisher(PointCloud2,  '/semantic_obstacle_points',           10)
        self.free_cloud_pub     = self.create_publisher(PointCloud2,  '/semantic_free_points',               10)

        total_startup = time.time() - self.startup_time
        self.get_logger().info("=" * 70)
        self.get_logger().info(f"✅ Production node ready [{total_startup:.2f}s total startup]")
        self.get_logger().info("Publishing:")
        self.get_logger().info("  /fusion_segmentation/traversability")
        self.get_logger().info("  /fusion_segmentation/semantic")
        self.get_logger().info("  /semantic_obstacle_points  → Nav2 marks obstacles")
        self.get_logger().info("  /semantic_free_points      → Nav2 clears false obstacles (slopes)")
        self.get_logger().info("=" * 70)

    # ---- Callbacks ----

    def depth_cb(self, msg):
        self.depth_img = self.bridge.imgmsg_to_cv2(msg, '16UC1')

    def caminfo_cb(self, msg):
        self.camera_K = msg.k  # [fx, 0, cx, 0, fy, cy, 0, 0, 1]

    # ---- Existing Methods (unchanged) ----

    def preprocess_image(self, img):
        """CLAHE preprocessing for low-light enhancement"""
        lab = cv2.cvtColor(img, cv2.COLOR_BGR2LAB)
        l, a, b = cv2.split(lab)
        clahe = cv2.createCLAHE(clipLimit=2.0, tileGridSize=(8, 8))
        l = clahe.apply(l)
        return cv2.cvtColor(cv2.merge((l, a, b)), cv2.COLOR_LAB2BGR)

    def segformer_infer(self, img_bgr):
        """SegFormer inference"""
        H, W = img_bgr.shape[:2]
        resized = cv2.resize(img_bgr, self.seg_infer_size, interpolation=cv2.INTER_LINEAR)
        inputs = self.feature_extractor(images=resized, return_tensors="pt")
        inputs = {k: v.to(self.device, non_blocking=True) for k, v in inputs.items()}

        with torch.no_grad():
            if self.fp16:
                with torch.amp.autocast('cuda', dtype=torch.float16):
                    logits = self.model(**inputs).logits
            else:
                logits = self.model(**inputs).logits

        upsampled = torch.nn.functional.interpolate(
            logits.float(), size=(H, W), mode="bilinear", align_corners=False
        )
        seg = upsampled.argmax(dim=1)[0]
        return seg.detach().cpu().numpy()

    def colorize(self, seg_np):
        """Generate semantic and traversability maps"""
        seg_clamped  = np.clip(seg_np, 0, self.num_classes - 1)
        semantic_map = self.id2semantic[seg_clamped]
        trav_map     = self.id2trav[seg_clamped].copy()

        h = trav_map.shape[0]
        if np.mean(trav_map[:h // 5, :, 2]) < 128:
            trav_map[:h // 6, :] = self.trav_colors["blocked"]

        return semantic_map, trav_map

    # ---- Helper: shared unprojection ----

    def _unproject(self, mask, depth_m, fx, fy, cx, cy, u, v):
        """
        Given a boolean mask, unproject those pixels to 3D points
        in base_link frame. Returns Nx3 float32 array or None.
        """
        if not np.any(mask):
            return None

        Xc = (u - cx) * depth_m / fx
        Yc = (v - cy) * depth_m / fy
        Zc = depth_m

        # Camera link frame → base_link frame
        # Camera: Z=forward, X=right, Y=down
        # base_link: X=forward, Y=left, Z=up
        X_base =  Zc[mask]
        Y_base = -Xc[mask]
        #Z_base = -Yc[mask]
        Z_base = np.zeros_like(X_base)

        return np.column_stack([X_base, Y_base, Z_base]).astype(np.float32)

    def _make_cloud(self, pts, stamp):
        """Pack a Nx3 float32 array into a PointCloud2 message."""
        cloud_header = Header()
        cloud_header.stamp = stamp
        cloud_header.frame_id = 'camera_link'
        #cloud_header.frame_id = 'camera_color_optical_frame'
        return pc2.create_cloud_xyz32(cloud_header, pts)

    # ---- Pointcloud Publishers ----

    def publish_clouds(self, seg_np, header):
        """
        From one seg_np frame, produce two pointclouds:
          1. obstacle cloud  — blocked classes  → Nav2 marks these as obstacles
          2. free cloud      — safe classes     → Nav2 clears these cells
                                                  (fixes false obstacles on slopes)
        Both clouds share the same depth unproject so we only do the
        heavy numpy work once per frame.
        """
        depth_m = self.depth_img.astype(np.float32) / 1000.0  # mm → m

        # Resize seg mask to match depth resolution if needed
        dH, dW = depth_m.shape
        if seg_np.shape != (dH, dW):
            seg_resized = cv2.resize(
                seg_np.astype(np.uint8), (dW, dH), interpolation=cv2.INTER_NEAREST
            )
        else:
            seg_resized = seg_np

        fx = self.camera_K[0]; cx = self.camera_K[2]
        fy = self.camera_K[4]; cy = self.camera_K[5]

        u, v = np.meshgrid(np.arange(dW), np.arange(dH))

        # Valid depth — computed once, shared by both clouds
        valid = (depth_m > 0.3) & (depth_m < 8.0)

        # ---- Obstacle cloud (blocked classes) ----
        obstacle_mask = np.isin(seg_resized, list(self.blocked_ids)) & valid
        pts_obstacle = self._unproject(obstacle_mask, depth_m, fx, fy, cx, cy, u, v)
        if pts_obstacle is not None:
            self.obstacle_cloud_pub.publish(self._make_cloud(pts_obstacle, header.stamp))

        # ---- Free cloud (safe classes — clears slope false positives) ----
        # We only use the LOWER half of the image for clearing.
        # The upper half is sky/far background — clearing those pixels
        # could incorrectly erase real obstacles at distance.
        # The lower half is ground directly in front of the robot — safe to clear.
        lower_half = np.zeros((dH, dW), dtype=bool)
        lower_half[dH // 2:, :] = True

        free_mask = np.isin(seg_resized, list(self.safe_ids)) & valid & lower_half
        pts_free = self._unproject(free_mask, depth_m, fx, fy, cx, cy, u, v)
        if pts_free is not None:
            self.free_cloud_pub.publish(self._make_cloud(pts_free, header.stamp))

    # ---- Main Callback ----

    def image_callback(self, msg):
        try:
            frame_start = time.time()

            if self.first_frame_time is None:
                self.first_frame_time = time.time()
                time_to_first = self.first_frame_time - self.startup_time
                self.get_logger().info(f"🎯 First frame received [{time_to_first:.2f}s from startup]")

            self.frame_count += 1

            # Preprocess
            preprocess_start = time.time()
            img = self.bridge.imgmsg_to_cv2(msg, "bgr8")
            img = self.preprocess_image(img)
            preprocess_time = time.time() - preprocess_start

            # Inference
            inference_start = time.time()
            seg_np = self.segformer_infer(img)
            inference_time = time.time() - inference_start

            # Colorize
            postprocess_start = time.time()
            semantic_map, trav_map = self.colorize(seg_np)
            postprocess_time = time.time() - postprocess_start

            # Publish visual outputs (unchanged)
            msg_sem = self.bridge.cv2_to_imgmsg(semantic_map, "bgr8")
            msg_sem.header = msg.header
            self.semantic_pub.publish(msg_sem)

            msg_trav = self.bridge.cv2_to_imgmsg(trav_map, "bgr8")
            msg_trav.header = msg.header
            self.trav_pub.publish(msg_trav)

            # Publish both obstacle and free pointclouds for Nav2
            if self.depth_img is not None and self.camera_K is not None:
                self.publish_clouds(seg_np, msg.header)

            # Track timing
            total_time = time.time() - frame_start
            self.preprocess_times.append(preprocess_time)
            self.inference_times.append(inference_time)
            self.postprocess_times.append(postprocess_time)
            self.total_times.append(total_time)

            if self.frame_count % 10 == 0:
                avg_preprocess  = np.mean(self.preprocess_times[-10:])
                avg_inference   = np.mean(self.inference_times[-10:])
                avg_postprocess = np.mean(self.postprocess_times[-10:])
                avg_total       = np.mean(self.total_times[-10:])
                fps = 1.0 / avg_total if avg_total > 0 else 0

                self.get_logger().info(
                    f"Frame {self.frame_count:4d} | "
                    f"Preproc: {avg_preprocess*1000:5.1f}ms | "
                    f"Inference: {avg_inference*1000:5.1f}ms | "
                    f"Postproc: {avg_postprocess*1000:5.1f}ms | "
                    f"Total: {avg_total*1000:5.1f}ms ({fps:.1f} FPS)"
                )

        except Exception as e:
            self.get_logger().error(f"Error in image_callback: {e}", throttle_duration_sec=5.0)


def main():
    rclpy.init()
    node = SegFormerTraversability()

    try:
        rclpy.spin(node)
    except KeyboardInterrupt:
        pass
    finally:
        if node.total_times:
            avg_total       = np.mean(node.total_times)
            avg_inference   = np.mean(node.inference_times)
            avg_preprocess  = np.mean(node.preprocess_times)
            avg_postprocess = np.mean(node.postprocess_times)
            fps = 1.0 / avg_total if avg_total > 0 else 0

            print("\n" + "=" * 70)
            print("📊 FINAL PERFORMANCE STATISTICS")
            print("=" * 70)
            print(f"Total Frames Processed: {node.frame_count}")
            print(f"Average Preprocessing:  {avg_preprocess*1000:6.2f}ms")
            print(f"Average Inference:      {avg_inference*1000:6.2f}ms")
            print(f"Average Postprocessing: {avg_postprocess*1000:6.2f}ms")
            print(f"Average Total Time:     {avg_total*1000:6.2f}ms")
            print(f"Average FPS:            {fps:6.2f}")
            print("=" * 70)

        try:
            node.destroy_node()
        except Exception:
            pass
        try:
            if rclpy.ok():
                rclpy.shutdown()
        except Exception:
            pass


if __name__ == "__main__":
    main()
