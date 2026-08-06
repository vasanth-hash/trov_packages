#!/usr/bin/env python3
"""
aruco_station_detector.py
Package : line_follower
Place at : line_follower/scripts/aruco_station_detector.py  (see install note at bottom)

Python port of aruco_station_detector.cpp. Same behavior, same topic "language",
same mission signalling — ported to Python so the beacon can reuse the proven
gpiod v2 path from delivery_runner.py (the C++ libgpiodcxx on this Tegra is v1
and kept failing to build).

Detects ArUco markers (DICT_4X4_50) from the RealSense color stream and, on top
of that, runs the delivery mission state machine that drives the red
line-follower node. It replaces the retired delivery_runner and now OWNS the
mission signalling that delivery_runner.py used to own:
  * BEACON LIGHT  — GPIO16, held HIGH via a persistent gpiod v2 holder thread.
  * BEEP LOUDSPEAKER — a continuous loop of beep_cut.mp3 via `sox play`.
  * VOICE ANNOUNCEMENTS — offline TTS via `espeak` -> `play` (no network).
  * ARRIVAL PULSE — GPIO32 pulsed N times via the gpio_pin32_control Bool topic.

SIGNAL TIMING (mirrors delivery_runner)
  /delivery/go accepted      -> beacon + beep ON  (through pre-leg wait, the
                                outbound drive, and any CONFIRMING hold).
  OUTBOUND arrival committed -> beacon + beep OFF, voice "Arrived at {route},
                                please unload", then pulse GPIO32.
  /delivery/unloaded accepted-> beacon + beep ON  (through the return wait/drive).
  Store arrival committed    -> beacon + beep OFF, voice "Arrived at store".

MISSION FLOW (multi-stop trips — /delivery/go and /delivery/unloaded RETIRED)
  EVEN-SIDE geometry only (odd side stubbed via the 100/101 direction beacon):
  marker ID INCREASES with distance from the store.

  1. UI publishes /delivery/stop_request (String name) one or more times to build
     current_trip (capped at max_stops=5; overflow / dupes handled -> future_trip).
  2. UI publishes /delivery/start (Empty). We sort current_trip DESCENDING and do
     a DIRECTION CHECK: creep forward looking for beacon 100 (facing even, OK) or
     101 (facing odd, wrong -> approach-then-rotate to flip). No beacon in
     direction_probe_sec -> STOP and hold (safe fallback).
  3. OUTBOUND: drive to the HIGHEST id, servicing NOTHING en route (arm ->
     hold/confirm arrival exactly as before).
  4. Service the max on arrival (stop, beacon/beep off, announce, pulse). Wait for
     /delivery/continue. On continue: approach-then-rotate to flip, phase=RETURN.
  5. RETURNING: stop at each remaining id in DESCENDING order (arm -> hold/confirm
     at each), waiting for /delivery/continue between stops. Never re-stop a
     serviced id. Live stop_request during return is accepted ONLY if its id is
     below the lowest already-serviced this return (still ahead, no turn) and the
     cap allows; otherwise -> future_trip ("next trip only").
  6. Reach Store (ID 3): move up to max_stops from the FRONT of future_trip (FIFO)
     into a fresh current_trip, state=IDLE, await /delivery/start.

  /delivery/flush_future (Empty) clears future_trip.
  CONFIRMING occlusion-vs-arrival hold is unchanged and wraps every arrival.

NOTE: cv_bridge is deliberately NOT used (custom OpenCV build ABI hazard).
Image -> ndarray conversion is done manually with numpy.

Works with both OpenCV ArUco APIs:
  - OpenCV >= 4.7 -> cv2.aruco.ArucoDetector
  - OpenCV <= 4.6 -> cv2.aruco.detectMarkers
"""

import os
import shutil
import subprocess
import tempfile
import threading
import time

import numpy as np
import cv2

import rclpy
from rclpy.node import Node
from rclpy.qos import QoSProfile, DurabilityPolicy, qos_profile_sensor_data

from sensor_msgs.msg import Image
from std_msgs.msg import String, Empty, Bool

try:
    import gpiod
    from gpiod.line import Direction, Value
    GPIOD_AVAILABLE = True
except ImportError:
    GPIOD_AVAILABLE = False


# ─────────────────────────────────────────────────────────────────────────────
# States
# ─────────────────────────────────────────────────────────────────────────────

class State:
    IDLE       = 'IDLE'
    DIR_CHECK  = 'DIR_CHECK'    # probing the 100/101 direction beacon at trip start
    WAITING    = 'WAITING'      # pre-leg neutral wait (operator clears the robot)
    OUTBOUND   = 'OUTBOUND'     # driving out to the max id (services nothing en route)
    ARRIVED    = 'ARRIVED'      # stopped at a serviced stop, awaiting /delivery/continue
    RETURNING  = 'RETURNING'    # driving down toward the store, servicing descending
    CONFIRMING = 'CONFIRMING'   # held, distinguishing occlusion vs true arrival


class LegKind:
    START           = 'START'
    ROTATE          = 'ROTATE'
    APPROACH_ROTATE = 'APPROACH_ROTATE'


class TripManager:
    """Holds the two trip queues and all insertion / ordering rules.

    Deliberately ROS-free and vision-free so the trip logic is testable on its
    own. The node calls into it; it never touches topics, GPIO, or the clock.

    EVEN-SIDE geometry (the only side built for now): marker ID INCREASES with
    distance from the store. A trip drives OUTBOUND to the highest requested id
    (servicing nothing on the way), services the max on arrival, then RETURNS
    servicing every remaining requested id in DESCENDING order down to the store.

    Queues:
      current_trip : active trip, capped at max_stops (default 5), unique ids.
      future_trip  : unbounded FIFO overflow / next-trip / return-rejected ids.
      serviced_ids : ids already serviced THIS trip (never re-stopped).
    """

    PHASE_IDLE     = 'IDLE'
    PHASE_OUTBOUND = 'OUTBOUND_TO_MAX'
    PHASE_RETURN   = 'RETURNING'

    def __init__(self, max_stops):
        self.max_stops = max_stops
        self.current_trip = []      # list[int], kept sorted DESC while a trip runs
        self.future_trip = []       # list[int], FIFO
        self.serviced_ids = set()   # int
        self.phase = self.PHASE_IDLE
        self.current_target = None  # int id we are driving to / just reached
        self.return_frontier = None # lowest id serviced so far (return accept gate)
        self.has_flipped = False    # whether we've already done the outbound->return flip

    # ---- pre-trip queueing (state IDLE) ----
    def add_pretrip(self, mid):
        if mid in self.current_trip or mid in self.serviced_ids:
            return 'duplicate'
        if len(self.current_trip) < self.max_stops:
            self.current_trip.append(mid)
            return 'current'
        # current full -> overflow to future (FIFO, no dupes)
        if mid in self.future_trip:
            return 'duplicate'
        self.future_trip.append(mid)
        return 'future'

    # ---- live insertion (trip running) ----
    def add_live(self, mid):
        if mid in self.current_trip or mid in self.serviced_ids:
            return 'duplicate'
        if mid in self.future_trip:
            return 'duplicate'

        if self.phase == self.PHASE_OUTBOUND:
            # Outbound may re-extend to a higher max. Any id (higher or lower)
            # that fits under the cap joins the trip; the driving code re-picks
            # the max. If cap full -> future.
            if len(self.current_trip) < self.max_stops:
                self.current_trip.append(mid)
                self.current_trip.sort(reverse=True)
                return 'current'
            self.future_trip.append(mid)
            return 'future'

        if self.phase == self.PHASE_RETURN:
            # Return NEVER turns around. return_frontier is the stop the robot is
            # currently at / heading to. Accept a new id ONLY if strictly below
            # it (still physically ahead toward the store) and under the cap;
            # anything >= frontier is behind the robot -> future_trip.
            if self.return_frontier is not None and mid >= self.return_frontier:
                self.future_trip.append(mid)
                return 'return_reject'
            if len(self.current_trip) < self.max_stops:
                self.current_trip.append(mid)
                self.current_trip.sort(reverse=True)
                return 'current'
            self.future_trip.append(mid)
            return 'future'

        # phase IDLE but state not IDLE (shouldn't happen) -> treat as pretrip
        return self.add_pretrip(mid)

    # ---- trip lifecycle ----
    def begin_trip(self):
        self.current_trip.sort(reverse=True)
        self.serviced_ids.clear()
        self.phase = self.PHASE_OUTBOUND
        self.has_flipped = False
        self.return_frontier = None
        self.current_target = self.current_trip[0] if self.current_trip else None

    def mark_serviced(self, mid):
        self.serviced_ids.add(mid)
        if mid in self.current_trip:
            self.current_trip.remove(mid)

    def next_after_service(self):
        """Highest remaining unserviced id, or None. Also sets current_target."""
        remaining = [i for i in self.current_trip if i not in self.serviced_ids]
        if not remaining:
            self.current_target = None
            return None
        remaining.sort(reverse=True)
        self.current_target = remaining[0]
        return remaining[0]

    def on_reached_store(self, max_stops):
        """Trip done. Move up to max_stops from the FRONT of future_trip into a
        fresh current_trip (FIFO). Returns the moved ids."""
        self.phase = self.PHASE_IDLE
        self.serviced_ids.clear()
        self.has_flipped = False
        self.return_frontier = None
        self.current_target = None
        self.current_trip = []
        moved = []
        while self.future_trip and len(moved) < max_stops:
            moved.append(self.future_trip.pop(0))
        self.current_trip = list(moved)
        return moved

    # ---- name helpers (node passes itself for id->name) ----
    def current_names(self, node):
        return [node._station_name_for_id(i) for i in self.current_trip]

    def future_names(self, node):
        return [node._station_name_for_id(i) for i in self.future_trip]


class ArucoStationDetector(Node):

    def __init__(self):
        super().__init__('aruco_station_detector')

        # ---- Parameters ----
        self._image_topic = self.declare_parameter(
            'image_topic', '/camera/camera/color/image_raw').value
        self._publish_debug_image = self.declare_parameter('publish_debug_image', True).value
        self._detection_cooldown_sec = self.declare_parameter('detection_cooldown_sec', 2.0).value

        # Mission tuning
        self._min_confirm_frames = self.declare_parameter('min_confirm_frames', 5).value
        self._target_lost_timeout_sec = self.declare_parameter('target_lost_timeout_sec', 1.0).value
        self._arrival_confirm_timeout_sec = self.declare_parameter('arrival_confirm_timeout_sec', 5.0).value
        self._map_name = self.declare_parameter('map_name', 'unknown').value
        self._pre_leg_wait_sec = self.declare_parameter('pre_leg_wait_sec', 5.0).value

        # Rotation control
        self._initial_store_seen = self.declare_parameter('initial_store_seen', 0).value
        self._store_seen_count = self._initial_store_seen

        # Beacon (GPIO16)
        self._use_gpiod_beacon = self.declare_parameter('use_gpiod_beacon', True).value
        self._gpio_chip_path = self.declare_parameter('gpio_chip_path', '/dev/gpiochip1').value
        self._gpio_line = self.declare_parameter('gpio_line', 9).value
        self._pin16_topic = self.declare_parameter('gpio_pin16_topic', 'gpio_pin16_control').value

        # Arrival pulse (GPIO32 via bridge topic)
        self._pin32_topic = self.declare_parameter('gpio_pin32_topic', 'gpio_pin32_control').value
        self._arrival_pulses = self.declare_parameter('arrival_pulses', 3).value
        self._arrival_pulse_on = self.declare_parameter('arrival_pulse_on_sec', 3.0).value
        self._arrival_pulse_off = self.declare_parameter('arrival_pulse_off_sec', 3.0).value

        # Beep loudspeaker
        self._beep_sound_path = self.declare_parameter('beep_sound_path', '/data/trov_ws/beep_cut.mp3').value
        self._beep_volume = self.declare_parameter('beep_volume', 2.5).value

        # Voice announcements (offline TTS)
        self._tts_rate = self.declare_parameter('tts_rate', 145).value
        self._tts_volume = self.declare_parameter('tts_volume', 20.0).value
        self._arrival_announcement = self.declare_parameter(
            'arrival_announcement', 'Arrived at {route}, please unload').value
        self._return_announcement = self.declare_parameter(
            'return_announcement', 'Arrived at store').value

        # Topic names
        self._line_start_topic = self.declare_parameter('line_follower_start_topic', '/line_follower/start').value
        self._line_stop_topic = self.declare_parameter('line_follower_stop_topic', '/line_follower/stop').value
        self._line_rotate_topic = self.declare_parameter('line_follower_rotate_topic', '/line_follower/rotate_180').value
        self._line_approach_rotate_topic = self.declare_parameter(
            'line_follower_approach_rotate_topic', '/line_follower/approach_then_rotate').value
        # Trip control topics (multi-stop). /delivery/go and /delivery/unloaded
        # are RETIRED; the trip is built with stop_request + start + continue.
        self._stop_request_topic = self.declare_parameter('stop_request_topic', '/delivery/stop_request').value
        self._start_topic = self.declare_parameter('start_topic', '/delivery/start').value
        self._continue_topic = self.declare_parameter('continue_topic', '/delivery/continue').value
        self._flush_future_topic = self.declare_parameter('flush_future_topic', '/delivery/flush_future').value
        self._status_topic = self.declare_parameter('status_topic', '/delivery/status').value
        self._routes_topic = self.declare_parameter('available_routes_topic', '/delivery/available_routes').value

        # ---- Trip / direction tuning ----
        self._max_stops = self.declare_parameter('max_stops', 5).value            # cap on current_trip
        self._dir_even_id = self.declare_parameter('direction_even_id', 100).value # beacon = facing EVEN side
        self._dir_odd_id = self.declare_parameter('direction_odd_id', 101).value   # beacon = facing ODD side
        self._dir_probe_sec = self.declare_parameter('direction_probe_sec', 10.0).value # creep-and-look budget before safe stop

        # ---- Marker ID -> Station name map (IDs 8 and 11 intentionally unused) ----
        self._station_names = {
            0:  'Store',
            # 1:  'Enclosure 6',
            2:  'Enclosure_9',
            # 3:  'Store',
            4:  'Enclosure_8',
            # 5:  'Station 2',
            6:  'Enclosure_7',
            # 7:  'Room 5',
            8:  'Enclosure_6',
            # 9:  'Enclosure 7',
            10: 'Room_5',
            12: 'Room_4',
            # 13: 'Room 11',
            14: 'Room_3',

        }
        self._store_id = 3
        self._name_to_id = {}
        for mid, name in self._station_names.items():
            self._name_to_id[name] = mid
            if name == 'Store':
                self._store_id = mid

        # ---- Mission state (single-threaded executor -> no lock needed) ----
        self._state = State.IDLE
        self._route_name = ''
        self._target_id = -1
        self._target_armed = False
        self._consecutive_target_frames = 0
        self._last_target_seen = self.get_clock().now()
        self._last_seen = {}  # id -> Time, for cooldown-limited detected_station

        # Trip queues + ordering rules (ROS-free helper object).
        self._trip = TripManager(self._max_stops)

        # Pre-leg wait / confirm / direction timers (one-shot / polled)
        self._pending_kind = LegKind.START
        self._pending_state = State.OUTBOUND
        self._wait_timer = None
        self._pre_confirm_state = State.OUTBOUND
        self._confirm_timer = None

        # Direction-check state (100/101 beacon probe at trip start)
        self._dir_timer = None
        self._dir_check_active = False
        self._dir_resolved = False
        self._dir_probe_start = self.get_clock().now()

        # ---- ArUco setup ----
        self._aruco_dict = cv2.aruco.getPredefinedDictionary(cv2.aruco.DICT_4X4_250)
        try:
            self._aruco_params = cv2.aruco.DetectorParameters()
            self._aruco_detector = cv2.aruco.ArucoDetector(self._aruco_dict, self._aruco_params)
            self._use_new_aruco_api = True
        except AttributeError:
            self._aruco_params = cv2.aruco.DetectorParameters_create()
            self._aruco_detector = None
            self._use_new_aruco_api = False

        # ---- Beacon / beep / tts threads ----
        self._start_beacon()
        self._start_beep()
        self._start_tts()

        # ---- Arrival pulse thread state ----
        self._pin32_stop = threading.Event()
        self._pin32_thread = None

        # ---- ROS interfaces ----
        self._image_sub = self.create_subscription(
            Image, self._image_topic, self._image_callback, qos_profile_sensor_data)

        self._station_pub = self.create_publisher(String, 'detected_station', 10)

        self._debug_image_pub = None
        if self._publish_debug_image:
            self._debug_image_pub = self.create_publisher(
                Image, 'aruco_debug_image', qos_profile_sensor_data)

        self._line_start_pub = self.create_publisher(Empty, self._line_start_topic, 10)
        self._line_stop_pub = self.create_publisher(Empty, self._line_stop_topic, 10)
        self._line_rotate_pub = self.create_publisher(Empty, self._line_rotate_topic, 10)
        self._line_approach_rotate_pub = self.create_publisher(Empty, self._line_approach_rotate_topic, 10)

        latched = QoSProfile(depth=1, durability=DurabilityPolicy.TRANSIENT_LOCAL)
        self._status_pub = self.create_publisher(String, self._status_topic, latched)
        self._routes_pub = self.create_publisher(String, self._routes_topic, latched)

        self._pin32_pub = self.create_publisher(Bool, self._pin32_topic, 10)
        self._pin16_pub = self.create_publisher(Bool, self._pin16_topic, 10)  # used only in topic-fallback mode

        self._stop_request_sub = self.create_subscription(
            String, self._stop_request_topic, self._stop_request_callback, 10)
        self._start_sub = self.create_subscription(
            Empty, self._start_topic, self._start_callback, 10)
        self._continue_sub = self.create_subscription(
            Empty, self._continue_topic, self._continue_callback, 10)
        self._flush_future_sub = self.create_subscription(
            Empty, self._flush_future_topic, self._flush_future_callback, 10)

        self._publish_available_routes()
        self._publish_status()

        self.get_logger().info(
            '\n[ArucoStationDetector] Ready (Python, multi-stop trips)\n'
            f'  image_topic        : {self._image_topic}\n'
            f'  stop_request       : {self._stop_request_topic}\n'
            f'  start / continue   : {self._start_topic}  /  {self._continue_topic}\n'
            f'  flush_future       : {self._flush_future_topic}\n'
            f'  line start/stop    : {self._line_start_topic}  /  {self._line_stop_topic}\n'
            f'  rotate / appr-rot  : {self._line_rotate_topic}  /  {self._line_approach_rotate_topic}\n'
            f'  status / routes    : {self._status_topic}  /  {self._routes_topic}\n'
            f'  confirm frames     : {self._min_confirm_frames}   lost timeout : {self._target_lost_timeout_sec:.2f}s\n'
            f'  arrival confirm    : {self._arrival_confirm_timeout_sec:.1f}s   pre_leg_wait : {self._pre_leg_wait_sec:.1f}s\n'
            f'  max_stops={self._max_stops}  dir_even={self._dir_even_id} dir_odd={self._dir_odd_id} '
            f'dir_probe={self._dir_probe_sec:.1f}s  initial_store_seen={self._initial_store_seen}\n'
            f'  beacon (gpio {self._gpio_chip_path}/{self._gpio_line}) : '
            f'{"OK" if self._beacon_ok else "DISABLED"}\n'
            f'  beep ({self._beep_sound_path} vol {self._beep_volume}x)\n'
            f'  voice (espeak+play, rate {self._tts_rate} vol {self._tts_volume}x) : '
            f'{"OK" if self._tts_ok else "DISABLED"}\n'
            f'  arrival pulse ({self._pin32_topic}) : {self._arrival_pulses} x '
            f'({self._arrival_pulse_on:.1f}s on / {self._arrival_pulse_off:.1f}s off)\n'
        )

    # =========================================================================
    # BEACON (GPIO16) — persistent gpiod v2 holder thread, or topic fallback
    # =========================================================================

    def _check_beacon(self):
        if not self._use_gpiod_beacon:
            self.get_logger().info(f'[GPIO] beacon driven via topic "{self._pin16_topic}" (Bool)')
            return True
        if not GPIOD_AVAILABLE:
            self.get_logger().warn('[GPIO] gpiod not importable — beacon DISABLED.')
            return False
        if not os.path.exists(self._gpio_chip_path):
            self.get_logger().warn(f'[GPIO] {self._gpio_chip_path} not found — beacon DISABLED.')
            return False
        try:
            with gpiod.request_lines(
                self._gpio_chip_path,
                consumer='aruco_beacon_check',
                config={
                    self._gpio_line: gpiod.LineSettings(
                        direction=Direction.OUTPUT, output_value=Value.INACTIVE)
                },
            ):
                pass
            self.get_logger().info(
                f'[GPIO] beacon check OK — {self._gpio_chip_path} line {self._gpio_line}')
            return True
        except Exception as e:
            self.get_logger().error(f'[GPIO] beacon check failed: {e} — beacon DISABLED.')
            return False

    def _start_beacon(self):
        self._beacon_ok = self._check_beacon()
        self._beacon_high_event = threading.Event()
        self._beacon_stop_event = threading.Event()
        self._beacon_thread = None
        if self._use_gpiod_beacon:
            self._beacon_thread = threading.Thread(
                target=self._beacon_holder_thread, daemon=True)
            self._beacon_thread.start()

    def _beacon_holder_thread(self):
        """Owns the gpiod line for the node's lifetime; HIGH while the event is set."""
        if not self._beacon_ok:
            self._beacon_stop_event.wait()
            return
        try:
            with gpiod.request_lines(
                self._gpio_chip_path,
                consumer='aruco_beacon',
                config={
                    self._gpio_line: gpiod.LineSettings(
                        direction=Direction.OUTPUT, output_value=Value.INACTIVE)
                },
            ) as req:
                self.get_logger().info('[GPIO16-thread] Line acquired — holder running')
                current_high = False
                while not self._beacon_stop_event.is_set():
                    want_high = self._beacon_high_event.is_set()
                    if want_high != current_high:
                        req.set_value(
                            self._gpio_line,
                            Value.ACTIVE if want_high else Value.INACTIVE)
                        current_high = want_high
                        self.get_logger().info(
                            f'[GPIO16-thread] pin16 -> {"HIGH" if want_high else "LOW"}')
                    self._beacon_high_event.wait(timeout=0.05)
                req.set_value(self._gpio_line, Value.INACTIVE)
                self.get_logger().info('[GPIO16-thread] Exiting — pin16 -> LOW')
        except Exception as e:
            self.get_logger().error(f'[GPIO16-thread] Fatal: {e}')

    def _gpio16_set(self, high):
        if self._use_gpiod_beacon and self._beacon_ok:
            if high:
                self._beacon_high_event.set()
            else:
                self._beacon_high_event.clear()
        else:
            m = Bool()
            m.data = bool(high)
            self._pin16_pub.publish(m)

    # =========================================================================
    # BEEP LOUDSPEAKER — continuous loop of beep_sound_path via `sox play`
    # =========================================================================

    def _start_beep(self):
        self._beep_active_event = threading.Event()
        self._beep_stop_event = threading.Event()
        self._beep_thread = threading.Thread(target=self._beep_loop_thread, daemon=True)
        self._beep_thread.start()

    def _beep_loop_thread(self):
        self.get_logger().info('[Beep-thread] Ready')
        warned_missing = False
        while not self._beep_stop_event.is_set():
            if not self._beep_active_event.wait(timeout=0.1):
                continue
            if self._beep_stop_event.is_set():
                break
            if not os.path.exists(self._beep_sound_path):
                if not warned_missing:
                    self.get_logger().warn(
                        f'[Beep-thread] Sound file not found: {self._beep_sound_path}')
                    warned_missing = True
                self._beep_active_event.wait(timeout=1.0)
                continue
            warned_missing = False

            while self._beep_active_event.is_set() and not self._beep_stop_event.is_set():
                try:
                    proc = subprocess.Popen(
                        ['play', '-q', self._beep_sound_path, 'vol', str(self._beep_volume)],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    while proc.poll() is None:
                        if not self._beep_active_event.is_set() or self._beep_stop_event.is_set():
                            proc.terminate()
                            try:
                                proc.wait(timeout=1.0)
                            except subprocess.TimeoutExpired:
                                proc.kill()
                            break
                        time.sleep(0.05)
                except Exception as e:
                    self.get_logger().error(f'[Beep-thread] play error: {e}')
                    time.sleep(0.5)
        self.get_logger().info('[Beep-thread] Exiting')

    def _beep_set(self, active):
        if active:
            self._beep_active_event.set()
        else:
            self._beep_active_event.clear()

    def _mission_signal(self, active):
        """Beacon + beep together (the outbound / return 'on the move' signal)."""
        self._gpio16_set(active)
        self._beep_set(active)

    # =========================================================================
    # VOICE ANNOUNCEMENTS — offline TTS: espeak renders a wav, `play` plays it
    # =========================================================================

    def _check_espeak(self):
        if shutil.which('espeak') is None:
            self.get_logger().warn(
                '[TTS] "espeak" not found — voice DISABLED. Install: sudo apt install espeak')
            return False
        if shutil.which('play') is None:
            self.get_logger().warn('[TTS] "play" (sox) not found — voice DISABLED.')
            return False
        return True

    def _start_tts(self):
        self._tts_ok = self._check_espeak()
        self._tts_queue = []
        self._tts_lock = threading.Lock()
        self._tts_new_event = threading.Event()
        self._tts_stop_event = threading.Event()
        self._tts_thread = threading.Thread(target=self._tts_worker_thread, daemon=True)
        self._tts_thread.start()

    def _tts_worker_thread(self):
        if not self._tts_ok:
            self._tts_stop_event.wait()
            return
        self.get_logger().info('[TTS-thread] Ready')
        while not self._tts_stop_event.is_set():
            if not self._tts_new_event.wait(timeout=0.2):
                continue
            self._tts_new_event.clear()
            if self._tts_stop_event.is_set():
                break
            with self._tts_lock:
                pending = self._tts_queue.copy()
                self._tts_queue.clear()
            for phrase in pending:
                if self._tts_stop_event.is_set():
                    break
                self._speak(phrase)
        self.get_logger().info('[TTS-thread] Exiting')

    def _speak(self, phrase):
        wav_path = None
        try:
            fd, wav_path = tempfile.mkstemp(prefix='aruco_tts_', suffix='.wav')
            os.close(fd)
            gen = subprocess.run(
                ['espeak', '-s', str(self._tts_rate), '-w', wav_path, phrase],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10.0)
            if gen.returncode != 0 or not os.path.exists(wav_path) or os.path.getsize(wav_path) == 0:
                self.get_logger().error(f'[TTS] espeak failed to render: "{phrase}"')
                return
            self.get_logger().info(f'[TTS] "{phrase}"')
            proc = subprocess.Popen(
                ['play', '-q', wav_path, 'vol', str(self._tts_volume)],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                proc.wait(timeout=15.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                self.get_logger().error(f'[TTS] play timed out for: "{phrase}"')
        except Exception as e:
            self.get_logger().error(f'[TTS] speak error (ignored): {e}')
        finally:
            if wav_path is not None:
                try:
                    os.remove(wav_path)
                except OSError:
                    pass

    def _tts_say(self, phrase):
        if not self._tts_ok:
            self.get_logger().info(f'[TTS] (disabled) would have said: "{phrase}"')
            return
        with self._tts_lock:
            self._tts_queue.append(phrase)
        self._tts_new_event.set()

    # =========================================================================
    # ARRIVAL PULSE — GPIO32 pulsed N times (background thread, non-blocking)
    # =========================================================================

    def _gpio32_set(self, value):
        m = Bool()
        m.data = bool(value)
        self._pin32_pub.publish(m)
        self.get_logger().info(f'[GPIO] pin32 -> {"HIGH" if value else "LOW"}')

    def _pulse_sleep(self, sec):
        deadline = time.time() + sec
        while time.time() < deadline:
            if self._pin32_stop.is_set():
                return
            time.sleep(0.05)

    def _pulse_pin32_async(self):
        if self._pin32_thread is not None and self._pin32_thread.is_alive():
            self._pin32_stop.set()
            self._pin32_thread.join(timeout=1.0)
        self._pin32_stop.clear()

        def _run():
            for i in range(self._arrival_pulses):
                if self._pin32_stop.is_set():
                    break
                self.get_logger().info(f'[Beacon] Pulse {i + 1}/{self._arrival_pulses}')
                self._gpio32_set(True)
                self._pulse_sleep(self._arrival_pulse_on)
                self._gpio32_set(False)
                if i < self._arrival_pulses - 1:
                    self._pulse_sleep(self._arrival_pulse_off)
            self.get_logger().info('[Beacon] Arrival pulse sequence complete')

        self._pin32_thread = threading.Thread(target=_run, daemon=True)
        self._pin32_thread.start()


    # =========================================================================
    # Small helpers  (status JSON extended for multi-stop trips)
    # =========================================================================

    def _station_name_for_id(self, mid):
        return self._station_names.get(mid, f'ID {mid}')

    @staticmethod
    def _format_route(template, route):
        return template.replace('{route}', route)

    def _secs_since(self, t):
        return (self.get_clock().now() - t).nanoseconds / 1e9

    def _set_state(self, s):
        self._state = s
        self._publish_status()

    def _names_for_ids(self, ids):
        return [self._station_name_for_id(i) for i in ids]

    def _publish_status(self):
        # Extended status: phase, current target, both queues (as names), and the
        # set already serviced this trip. Kept as a single JSON string so the UI
        # parses it the same way it always has.
        tgt = self._station_name_for_id(self._target_id) if self._target_id >= 0 else ''
        cur_names = self._names_for_ids(self._trip.current_trip)
        fut_names = self._names_for_ids(self._trip.future_trip)
        srv_names = self._names_for_ids(sorted(self._trip.serviced_ids, reverse=True))
        cur_json = ', '.join(f'"{n}"' for n in cur_names)
        fut_json = ', '.join(f'"{n}"' for n in fut_names)
        srv_json = ', '.join(f'"{n}"' for n in srv_names)
        m = String()
        m.data = (
            '{'
            f'"state": "{self._state}", '
            f'"phase": "{self._trip.phase}", '
            f'"route": "{self._route_name}", '
            f'"target": "{tgt}", '
            f'"current_trip": [{cur_json}], '
            f'"future_trip": [{fut_json}], '
            f'"serviced": [{srv_json}], '
            f'"map": "{self._map_name}"'
            '}'
        )
        self._status_pub.publish(m)

    def _publish_available_routes(self):
        names = [f'"{n}"' for i, n in self._station_names.items() if i != self._store_id]
        m = String()
        m.data = f'{{"map": "{self._map_name}", "routes": [{", ".join(names)}]}}'
        self._routes_pub.publish(m)

    # =========================================================================
    # Follower signalling
    # =========================================================================

    def _fire_leg_signal(self, kind):
        if kind == LegKind.APPROACH_ROTATE:
            self._line_approach_rotate_pub.publish(Empty())
        elif kind == LegKind.ROTATE:
            self._line_rotate_pub.publish(Empty())
        else:
            self._line_start_pub.publish(Empty())

    def _cancel_wait_timer(self):
        if self._wait_timer is not None:
            self._wait_timer.cancel()
            self.destroy_timer(self._wait_timer)
            self._wait_timer = None

    def _cancel_confirm_timer(self):
        if self._confirm_timer is not None:
            self._confirm_timer.cancel()
            self.destroy_timer(self._confirm_timer)
            self._confirm_timer = None

    def _cancel_dir_timer(self):
        if self._dir_timer is not None:
            self._dir_timer.cancel()
            self.destroy_timer(self._dir_timer)
            self._dir_timer = None

    # =========================================================================
    # Leg driving toward a single target id (arm -> hold/confirm on arrival)
    # =========================================================================

    def _begin_drive_to(self, target_id, kind, next_state):
        """Arm `target_id`, fire the follower after the pre-leg wait, enter
        `next_state`. Shared by outbound and every return hop."""
        self._target_id = target_id
        self._target_armed = False
        self._consecutive_target_frames = 0
        self._last_target_seen = self.get_clock().now()

        self._cancel_confirm_timer()

        self._pending_kind = kind
        self._pending_state = next_state
        self._set_state(State.WAITING)

        self._cancel_wait_timer()
        self._wait_timer = self.create_timer(self._pre_leg_wait_sec, self._on_wait_elapsed)

        kstr = ('approach-then-rotate' if kind == LegKind.APPROACH_ROTATE
                else 'rotate-180 then follow' if kind == LegKind.ROTATE else 'start')
        self.get_logger().info(
            f'Pre-leg wait {self._pre_leg_wait_sec:.1f}s before driving to '
            f'{self._station_name_for_id(target_id)} (marker {target_id}, {kstr}). '
            f'Clear the robot. (beacon + beep already ON)')

    def _on_wait_elapsed(self):
        self._cancel_wait_timer()  # one-shot
        if self._state != State.WAITING:
            return
        self._last_target_seen = self.get_clock().now()
        self._fire_leg_signal(self._pending_kind)
        self._set_state(self._pending_state)
        self.get_logger().info(
            f'Wait elapsed -- driving to marker {self._target_id} '
            f'({self._station_name_for_id(self._target_id)}).')

    def _reextend_outbound_target(self, new_max):
        """A higher stop was requested while we were still OUTBOUND to a lower
        one. Re-point the current outbound leg at `new_max` so the robot blows
        past the old (now non-max) target and only stops at the true max.

        This keeps the 'outbound services nothing en route' contract intact:
        without it the robot would treat the old, lower target as the trip
        maximum, service it there, and then rotate the WRONG way toward the
        higher marker on /delivery/continue.

        Called only while the robot is actually on (or about to start) the
        outbound leg — states OUTBOUND, CONFIRMING, or the pre-leg WAITING that
        precedes the outbound drive."""
        old = self._target_id
        self._target_id = new_max
        self._trip.current_target = new_max
        self._target_armed = False
        self._consecutive_target_frames = 0
        self._last_target_seen = self.get_clock().now()

        if self._state == State.WAITING:
            # Pre-leg wait before the outbound drive has even started: just
            # re-point. The pending wait timer will fire toward the new max; the
            # robot isn't moving yet, so nothing else to do.
            self.get_logger().info(
                f'[re-extend] Outbound target raised {old} -> {new_max} during '
                f'pre-leg wait; will drive to {self._station_name_for_id(new_max)} '
                f'(marker {new_max}) when the wait elapses.')
            self._publish_status()
            return

        # OUTBOUND or CONFIRMING: the robot is on the move / held near the old
        # target. Drop any arrival-confirm hold and make sure we're driving.
        self._cancel_confirm_timer()
        if self._state == State.CONFIRMING:
            # We had stopped at the old target to confirm arrival — abandon that
            # and resume forward toward the farther max.
            self._line_start_pub.publish(Empty())
        self._set_state(State.OUTBOUND)
        self.get_logger().info(
            f'[re-extend] Higher stop added — outbound target raised {old} -> '
            f'{new_max}. Passing intermediate stops (they are serviced on the '
            f'return) and driving to {self._station_name_for_id(new_max)} '
            f'(marker {new_max}) as the new max.')

    # =========================================================================
    # /delivery/stop_request  — queue a stop by name (dedupe, 5-cap -> future)
    # =========================================================================

    def _stop_request_callback(self, msg):
        route = msg.data.strip()
        if not route:
            self.get_logger().warn('[/delivery/stop_request] Empty station name — ignoring')
            return
        if route not in self._name_to_id:
            self.get_logger().error(
                f'[/delivery/stop_request] Unknown station "{route}" — no matching marker. Ignoring.')
            return
        mid = self._name_to_id[route]
        if mid == self._store_id:
            self.get_logger().warn('[/delivery/stop_request] Store is the return point, not a stop — ignoring.')
            return

        # If a trip is actively running, route through the live-insertion rules;
        # otherwise it's a plain pre-trip queue add.
        if self._state in (State.IDLE,):
            result = self._trip.add_pretrip(mid)
        else:
            result = self._trip.add_live(mid)

        name = self._station_name_for_id(mid)
        if result == 'current':
            self.get_logger().info(f'[stop_request] "{name}" added to current_trip {self._trip.current_names(self)}.')
        elif result == 'future':
            self.get_logger().info(
                f'[stop_request] "{name}" -> future_trip (current full or return-frontier rule). '
                f'future={self._trip.future_names(self)}')
            self._tts_say(f'{name} added to next trip')
        elif result == 'duplicate':
            self.get_logger().info(f'[stop_request] "{name}" already queued or serviced — ignoring duplicate.')
        elif result == 'return_reject':
            self.get_logger().info(
                f'[stop_request] On return trip — "{name}" is not below the return frontier, '
                f'cannot service until next trip. Stored in future_trip.')
            self._tts_say(f'On return trip. {name} added to next trip')

        # If this live add raised the OUTBOUND max above the stop we are
        # currently driving to (or holding at, or about to start toward),
        # re-point the outbound leg NOW. Otherwise the robot would service the
        # old, lower target as the destination and then turn the wrong way on
        # /delivery/continue. (Only meaningful while phase is OUTBOUND; a stop
        # added while ARRIVED is picked up by the /delivery/continue logic
        # instead, which keeps heading outbound when a farther stop remains.)
        if result == 'current' and self._trip.phase == self._trip.PHASE_OUTBOUND:
            new_max = self._trip.current_trip[0]  # add_live keeps it sorted DESC
            on_outbound_leg = (
                self._state in (State.OUTBOUND, State.CONFIRMING)
                or (self._state == State.WAITING
                    and self._pending_state == State.OUTBOUND))
            if on_outbound_leg and new_max > self._target_id:
                self._reextend_outbound_target(new_max)

        self._publish_status()

    # =========================================================================
    # /delivery/start  — launch the current_trip (highest id first)
    # =========================================================================

    def _start_callback(self, _msg):
        if self._state != State.IDLE:
            self.get_logger().warn(
                f'[/delivery/start] Ignored — a trip is already running (state {self._state}).')
            return
        if not self._trip.current_trip:
            self.get_logger().warn('[/delivery/start] No stops requested — current_trip is empty.')
            self._tts_say('No stops requested')
            return

        self._trip.begin_trip()  # sort descending, phase = OUTBOUND_TO_MAX, clear serviced
        self._route_name = ''

        # Beacon + beep ON for the whole outbound movement.
        self._mission_signal(True)
        self.get_logger().info('[Mission] Beacon ON + Beep START (trip start)')

        self.get_logger().info(
            f'[/delivery/start] Trip begins. current_trip={self._trip.current_names(self)} '
            f'(descending). Direction check for EVEN side (want marker {self._dir_even_id}).')

        # Direction check first: look for the 100/101 beacon near the store.
        self._begin_direction_check()

    # =========================================================================
    # /delivery/continue  — leave the current stop, advance the trip
    # =========================================================================

    def _continue_callback(self, _msg):
        if self._state != State.ARRIVED:
            self.get_logger().warn(
                f'[/delivery/continue] Ignored — state is {self._state} (must be ARRIVED at a stop).')
            return

        # Mark the just-serviced stop done (only now, so a live higher insert
        # before continue could still have re-extended it — but per spec, only
        # the OUTBOUND max can re-extend; return never does).
        serviced_id = self._trip.current_target
        if serviced_id is not None:
            self._trip.mark_serviced(serviced_id)

        # Beacon + beep back ON for the next movement.
        self._mission_signal(True)

        nxt = self._trip.next_after_service()
        if nxt is None:
            # Nothing left to service -> return to the Store.
            self._begin_return_to_store()
            return

        if self._trip.phase == self._trip.PHASE_OUTBOUND:
            # Only flip to RETURN if the stop we just serviced really was the
            # trip maximum. If a farther (higher-id) stop was added while we were
            # driving to / parked at this one, `nxt` is HIGHER than what we just
            # serviced -> keep heading OUTBOUND (no flip, no rotate) to reach the
            # true max first, honouring the "outbound to the max" contract.
            if serviced_id is not None and nxt > serviced_id:
                self.get_logger().info(
                    f'[/delivery/continue] A farther stop is still ahead — '
                    f'continuing OUTBOUND to {self._station_name_for_id(nxt)} '
                    f'(marker {nxt}) before turning around.')
                self._begin_drive_to(nxt, LegKind.START, State.OUTBOUND)
            else:
                # We just serviced the max on arrival. Now flip to begin the return.
                self.get_logger().info(
                    f'[/delivery/continue] Max serviced. Rotating to begin RETURN. '
                    f'Next stop after flip: {self._station_name_for_id(nxt)} (marker {nxt}).')
                self._trip.phase = self._trip.PHASE_RETURN
                self._trip.has_flipped = True
                # Frontier = the stop we're now heading to. Any live request >= this
                # is behind the robot -> rejected (no turn). Accept only strictly below.
                self._trip.return_frontier = nxt
                # Approach-then-rotate to flip, then drive to the next (highest remaining).
                self._begin_drive_to(nxt, LegKind.APPROACH_ROTATE, State.RETURNING)
        else:
            # Already returning: just drive on to the next lower stop, no rotate.
            self._trip.return_frontier = nxt   # current heading target = frontier
            self.get_logger().info(
                f'[/delivery/continue] Returning — next stop '
                f'{self._station_name_for_id(nxt)} (marker {nxt}), frontier={nxt}.')
            self._begin_drive_to(nxt, LegKind.START, State.RETURNING)

    def _begin_return_to_store(self):
        self._trip.phase = self._trip.PHASE_RETURN
        # If we're still facing outbound (i.e. only one stop, the max, existed),
        # we must flip; otherwise we're already heading down and just continue.
        if not self._trip.has_flipped:
            self._trip.has_flipped = True
            kind = LegKind.APPROACH_ROTATE
            self.get_logger().info('[Mission] No stops left — rotating to head back to Store.')
        else:
            kind = LegKind.START
            self.get_logger().info('[Mission] No stops left — heading back to Store.')
        self._begin_drive_to(self._store_id, kind, State.RETURNING)

    # =========================================================================
    # /delivery/flush_future  — clear the future_trip queue
    # =========================================================================

    def _flush_future_callback(self, _msg):
        n = len(self._trip.future_trip)
        self._trip.future_trip.clear()
        self.get_logger().info(f'[/delivery/flush_future] Cleared {n} pending future stop(s).')
        self._tts_say('Future trips cleared')
        self._publish_status()

    # =========================================================================
    # Direction check (100 = even side facing, 101 = odd side facing)
    # =========================================================================

    def _begin_direction_check(self):
        """Right after start, look for the direction beacon near the store.
        EVEN side wants marker _dir_even_id (100). If we instead see the odd
        beacon (101), we're facing the wrong way -> approach-then-rotate to flip.
        If neither is seen, drive ahead up to _dir_probe_sec and keep watching;
        if still nothing, STOP and hold (safe fallback)."""
        self._dir_check_active = True
        self._dir_resolved = False
        self._set_state(State.DIR_CHECK)
        # Start creeping forward so a not-immediately-visible beacon can appear.
        self._fire_leg_signal(LegKind.START)
        self._dir_probe_start = self.get_clock().now()
        self._cancel_dir_timer()
        self._dir_timer = self.create_timer(0.2, self._on_dir_tick)  # polled in image cb too
        self.get_logger().info(
            f'[direction] Probing up to {self._dir_probe_sec:.1f}s for beacon '
            f'{self._dir_even_id}(even)/{self._dir_odd_id}(odd).')

    def _resolve_direction(self, facing_even):
        """Called once the beacon is seen (or the probe decides)."""
        if self._dir_resolved:
            return
        self._dir_resolved = True
        self._dir_check_active = False
        self._cancel_dir_timer()

        max_id = self._trip.current_target  # highest, set by begin_trip
        if facing_even:
            self.get_logger().info(
                f'[direction] EVEN beacon seen — correctly oriented. Driving to max '
                f'{self._station_name_for_id(max_id)} (marker {max_id}).')
            self._begin_drive_to(max_id, LegKind.START, State.OUTBOUND)
        else:
            self.get_logger().info(
                f'[direction] Wrong orientation (odd beacon) — approach-then-rotate, '
                f'then drive to max {self._station_name_for_id(max_id)} (marker {max_id}).')
            self._trip.has_flipped = True
            self._begin_drive_to(max_id, LegKind.APPROACH_ROTATE, State.OUTBOUND)

    def _on_dir_tick(self):
        if not self._dir_check_active:
            self._cancel_dir_timer()
            return
        if self._secs_since(self._dir_probe_start) >= self._dir_probe_sec:
            # Timed out with no beacon -> safe stop.
            self._dir_check_active = True  # keep flag but stop moving
            self._cancel_dir_timer()
            self._line_stop_pub.publish(Empty())
            self._mission_signal(False)
            self._dir_resolved = True
            self._set_state(State.IDLE)
            self.get_logger().error(
                f'[direction] No beacon seen within {self._dir_probe_sec:.1f}s — STOPPED and '
                f'holding. Check robot orientation / beacon placement, then /delivery/start again.')
            self._tts_say('Direction beacon not found. Stopping.')

    # =========================================================================
    # Per-frame mission logic
    # =========================================================================

    def _process_mission_detection(self, ids, now):
        # --- Direction check consumes frames while DIR_CHECK ---
        if self._state == State.DIR_CHECK:
            if self._dir_even_id in ids:
                self._resolve_direction(facing_even=True)
            elif self._dir_odd_id in ids:
                self._resolve_direction(facing_even=False)
            return

        if self._state not in (State.OUTBOUND, State.RETURNING, State.CONFIRMING):
            return
        if self._target_id < 0:
            return

        target_visible = self._target_id in ids

        # CONFIRMING: robot is HELD, distinguishing occlusion vs arrival.
        if self._state == State.CONFIRMING:
            if target_visible:
                self._cancel_confirm_timer()
                self._last_target_seen = now
                self._line_start_pub.publish(Empty())  # resume driving toward it
                self._set_state(self._pre_confirm_state)
                self.get_logger().info(
                    f'Marker {self._target_id} ({self._station_name_for_id(self._target_id)}) '
                    f'reappeared during confirm-hold — occlusion, resuming ({self._pre_confirm_state}).')
            return

        # OUTBOUND / RETURNING: arm the target, then watch for it to leave view.
        if target_visible:
            self._last_target_seen = now
            if not self._target_armed:
                self._consecutive_target_frames += 1
                if self._consecutive_target_frames >= self._min_confirm_frames:
                    self._target_armed = True
                    self.get_logger().info(
                        f'Target marker {self._target_id} '
                        f'({self._station_name_for_id(self._target_id)}) confirmed over '
                        f'{self._min_confirm_frames} frames — will hold-and-confirm when it leaves view')
        else:
            self._consecutive_target_frames = 0
            if self._target_armed:
                if self._secs_since(self._last_target_seen) >= self._target_lost_timeout_sec:
                    self._enter_confirming()

    def _enter_confirming(self):
        self._line_stop_pub.publish(Empty())  # hold in place (beacon + beep stay ON)
        self._pre_confirm_state = self._state
        self._set_state(State.CONFIRMING)

        self._cancel_confirm_timer()
        self._confirm_timer = self.create_timer(
            self._arrival_confirm_timeout_sec, self._on_confirm_elapsed)

        self.get_logger().info(
            f'Marker {self._target_id} ({self._station_name_for_id(self._target_id)}) left view — '
            f'HOLDING up to {self._arrival_confirm_timeout_sec:.1f}s. '
            f'Reappear=occlusion (resume), else commit arrival.')

    def _on_confirm_elapsed(self):
        self._cancel_confirm_timer()  # one-shot
        if self._state != State.CONFIRMING:
            return
        self._finalize_arrival()

    def _finalize_arrival(self):
        self._line_stop_pub.publish(Empty())  # ensure held
        arrived_at_store = (self._pre_confirm_state == State.RETURNING
                            and self._target_id == self._store_id)
        reached = self._station_name_for_id(self._target_id)

        if arrived_at_store:
            # ---- Whole trip finished: unload future_trip into current_trip ----
            self._store_seen_count += 1
            moved = self._trip.on_reached_store(self._max_stops)
            self._route_name = ''
            self._target_id = -1
            self._target_armed = False
            self._consecutive_target_frames = 0
            self._set_state(State.IDLE)

            self._mission_signal(False)
            self.get_logger().info('[Mission] Return complete — back home. Beacon OFF, Beep STOP')
            self._tts_say(self._return_announcement)

            if moved:
                self.get_logger().info(
                    f'[Mission] Loaded {len(moved)} stop(s) from future_trip into current_trip: '
                    f'{self._names_for_ids(moved)}. Awaiting /delivery/start. '
                    f'store_seen={self._store_seen_count}')
                self._tts_say(f'{len(moved)} stops loaded for next trip')
            else:
                self.get_logger().info(
                    f'[Mission] No future stops queued — idle. store_seen={self._store_seen_count}')
        else:
            # ---- Arrived at a delivery stop: service it, await /delivery/continue ----
            self._route_name = reached
            self._set_state(State.ARRIVED)

            self._mission_signal(False)
            self.get_logger().info(f'[Mission] ARRIVED at "{reached}" — Beacon OFF, Beep STOP')

            announcement = self._format_route(self._arrival_announcement, reached)
            self._tts_say(announcement)
            self._pulse_pin32_async()

            self.get_logger().info(
                f'Arrival committed at "{reached}". Awaiting /delivery/continue. '
                f'phase={self._trip.phase} serviced_next={self._trip.current_target}')
    # =========================================================================
    # Image conversion (manual, cv_bridge-free) + callback
    # =========================================================================

    def _to_bgr(self, msg):
        h, w, step = msg.height, msg.width, msg.step
        buf = np.frombuffer(msg.data, dtype=np.uint8)
        enc = msg.encoding
        try:
            if enc == 'bgr8':
                img = buf.reshape((h, step))[:, :w * 3].reshape((h, w, 3))
                return img.copy()
            if enc == 'rgb8':
                img = buf.reshape((h, step))[:, :w * 3].reshape((h, w, 3))
                return cv2.cvtColor(img, cv2.COLOR_RGB2BGR)
            if enc == 'mono8':
                img = buf.reshape((h, step))[:, :w].reshape((h, w))
                return cv2.cvtColor(img, cv2.COLOR_GRAY2BGR)
        except ValueError:
            return None
        self.get_logger().error(
            f'Unsupported image encoding: {enc}', throttle_duration_sec=5.0)
        return None

    def _to_image_msg(self, bgr, header):
        msg = Image()
        msg.header = header
        msg.height = bgr.shape[0]
        msg.width = bgr.shape[1]
        msg.encoding = 'bgr8'
        msg.is_bigendian = 0
        msg.step = bgr.shape[1] * 3
        msg.data = bgr.tobytes()
        return msg

    def _detect_markers(self, gray):
        if self._use_new_aruco_api:
            corners, ids, _ = self._aruco_detector.detectMarkers(gray)
        else:
            corners, ids, _ = cv2.aruco.detectMarkers(
                gray, self._aruco_dict, parameters=self._aruco_params)
        id_list = [] if ids is None else [int(x) for x in ids.flatten()]
        return corners, ids, id_list

    def _image_callback(self, msg):
        image = self._to_bgr(msg)
        if image is None:
            return

        gray = cv2.cvtColor(image, cv2.COLOR_BGR2GRAY)
        corners, ids, id_list = self._detect_markers(gray)

        now = self.get_clock().now()

        # Mission logic runs every frame (target visible or not) so the
        # out-of-view timeout is evaluated even on empty frames.
        self._process_mission_detection(id_list, now)

        # Cooldown-limited detected_station publishing.
        for mid in id_list:
            name = self._station_names.get(mid, f'Unknown station (ID {mid})')
            last = self._last_seen.get(mid)
            if last is None or (now - last).nanoseconds / 1e9 > self._detection_cooldown_sec:
                self.get_logger().info(f'Detected marker ID {mid} -> Station: {name}')
                out = String()
                out.data = name
                self._station_pub.publish(out)
                self._last_seen[mid] = now

        # Debug image with drawn markers + station labels.
        if (self._debug_image_pub is not None
                and self._debug_image_pub.get_subscription_count() > 0):
            annotated = image.copy()
            if ids is not None and len(id_list) > 0:
                cv2.aruco.drawDetectedMarkers(annotated, corners, ids)
                for i, mid in enumerate(id_list):
                    label = self._station_names.get(mid, 'Unknown')
                    tl = corners[i][0][0]
                    cv2.putText(annotated, label, (int(tl[0]), int(tl[1]) - 12),
                                cv2.FONT_HERSHEY_SIMPLEX, 0.9, (0, 255, 0), 2)
            self._debug_image_pub.publish(self._to_image_msg(annotated, msg.header))

    # =========================================================================
    # Shutdown
    # =========================================================================

    def destroy_node(self):
        self.get_logger().info('[ArucoStationDetector] Shutting down — beacon LOW, beep STOP, TTS STOP')
        try:
            self._mission_signal(False)
        except Exception:
            pass

        self._pin32_stop.set()

        self._beep_stop_event.set()
        self._beep_active_event.set()   # unblock the beep thread if waiting

        self._tts_stop_event.set()
        self._tts_new_event.set()       # unblock the tts thread if waiting

        self._beacon_stop_event.set()
        self._beacon_high_event.set()   # unblock the beacon thread if waiting

        if self._beacon_thread is not None:
            self._beacon_thread.join(timeout=2.0)
        self._beep_thread.join(timeout=3.0)
        self._tts_thread.join(timeout=3.0)
        if self._pin32_thread is not None:
            self._pin32_thread.join(timeout=2.0)

        super().destroy_node()


def main(args=None):
    rclpy.init(args=args)
    node = ArucoStationDetector()
    try:
        rclpy.spin(node)  # single-threaded executor -> state machine stays lock-free
    except KeyboardInterrupt:
        pass
    finally:
        node.destroy_node()
        try:
            rclpy.shutdown()
        except Exception:
            pass


if __name__ == '__main__':
    main()