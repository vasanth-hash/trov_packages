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

MISSION FLOW
  1. UI publishes /delivery/go (std_msgs/String) with a station NAME.
  2. Map name -> marker ID, start follower, state=OUTBOUND.
  3. Drive watching ONLY the target ID. After min_confirm_frames CONSECUTIVE
     sightings the target is "armed".
  4. Once armed, when the target leaves view for target_lost_timeout_sec we HOLD
     (stop) and enter CONFIRMING rather than declaring arrival outright.
  5. In CONFIRMING we wait up to arrival_confirm_timeout_sec:
       * marker REAPPEARS  -> it was occlusion; cancel timer, resume, back to leg.
       * never reappears   -> commit arrival (true arrival OR genuine loss).
  6. UI publishes /delivery/unloaded -> return leg to Store (ID 3), state=RETURNING.
     Same arm -> hold/confirm -> stop, state=IDLE.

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
    WAITING    = 'WAITING'
    OUTBOUND   = 'OUTBOUND'
    ARRIVED    = 'ARRIVED'
    RETURNING  = 'RETURNING'
    CONFIRMING = 'CONFIRMING'


class LegKind:
    START           = 'START'
    ROTATE          = 'ROTATE'
    APPROACH_ROTATE = 'APPROACH_ROTATE'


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
        self._rotate_on_go = self.declare_parameter('rotate_on_go', True).value
        self._rotate_on_unloaded = self.declare_parameter('rotate_on_unloaded', True).value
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
        self._go_topic = self.declare_parameter('go_topic', '/delivery/go').value
        self._unloaded_topic = self.declare_parameter('unloaded_topic', '/delivery/unloaded').value
        self._status_topic = self.declare_parameter('status_topic', '/delivery/status').value
        self._routes_topic = self.declare_parameter('available_routes_topic', '/delivery/available_routes').value

        # ---- Marker ID -> Station name map (IDs 8 and 11 intentionally unused) ----
        self._station_names = {
            0:  'Room 3',
            1:  'Enclosure 6',
            2:  'Enclosure 9',
            3:  'Store',
            4:  'Station 1',
            5:  'Station 2',
            6:  'Room 4',
            7:  'Room 5',
            9:  'Enclosure 7',
            10: 'Enclosure 8',
            12: 'Room 10',
            13: 'Room 11',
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

        # Pre-leg wait / confirm timers (one-shot)
        self._pending_kind = LegKind.START
        self._pending_state = State.OUTBOUND
        self._wait_timer = None
        self._pre_confirm_state = State.OUTBOUND
        self._confirm_timer = None

        # ---- ArUco setup ----
        self._aruco_dict = cv2.aruco.getPredefinedDictionary(cv2.aruco.DICT_4X4_50)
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

        self._go_sub = self.create_subscription(String, self._go_topic, self._go_callback, 10)
        self._unloaded_sub = self.create_subscription(Empty, self._unloaded_topic, self._unloaded_callback, 10)

        self._publish_available_routes()
        self._publish_status()

        self.get_logger().info(
            '\n[ArucoStationDetector] Ready (Python)\n'
            f'  image_topic        : {self._image_topic}\n'
            f'  go / unloaded      : {self._go_topic}  /  {self._unloaded_topic}\n'
            f'  line start/stop    : {self._line_start_topic}  /  {self._line_stop_topic}\n'
            f'  rotate / appr-rot  : {self._line_rotate_topic}  /  {self._line_approach_rotate_topic}\n'
            f'  status / routes    : {self._status_topic}  /  {self._routes_topic}\n'
            f'  confirm frames     : {self._min_confirm_frames}   lost timeout : {self._target_lost_timeout_sec:.2f}s\n'
            f'  arrival confirm    : {self._arrival_confirm_timeout_sec:.1f}s   pre_leg_wait : {self._pre_leg_wait_sec:.1f}s\n'
            f'  rotate_on_go={self._rotate_on_go}  rotate_on_unloaded={self._rotate_on_unloaded}  '
            f'initial_store_seen={self._initial_store_seen}\n'
            f'  beacon (gpio {self._gpio_chip_path}/{self._gpio_line}) : '
            f'{"OK" if self._beacon_ok else "DISABLED"}\n'
            f'  beep ({self._beep_sound_path} vol {self._beep_volume}x)\n'
            f'  voice (espeak+play, rate {self._tts_rate} vol {self._tts_volume}x) : '
            f'{"OK" if self._tts_ok else "DISABLED"}\n'
            f'  arrival pulse ({self._pin32_topic}) : {self._arrival_pulses} x '
            f'({self._arrival_pulse_on:.1f}s on / {self._arrival_pulse_off:.1f}s off)\n'
        )

    # =========================================================================
    # Small helpers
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

    def _publish_status(self):
        m = String()
        m.data = f'{{"state": "{self._state}", "route": "{self._route_name}", "map": "{self._map_name}"}}'
        self._status_pub.publish(m)

    def _publish_available_routes(self):
        names = [f'"{n}"' for i, n in self._station_names.items() if i != self._store_id]
        m = String()
        m.data = f'{{"map": "{self._map_name}", "routes": [{", ".join(names)}]}}'
        self._routes_pub.publish(m)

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
    # Follower signalling + leg scheduling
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

    def _schedule_leg(self, target_id, kind, next_state):
        self._target_id = target_id
        self._target_armed = False
        self._consecutive_target_frames = 0
        self._last_target_seen = self.get_clock().now()

        self._cancel_confirm_timer()  # a new leg supersedes any half-finished hold

        self._pending_kind = kind
        self._pending_state = next_state
        self._set_state(State.WAITING)

        self._cancel_wait_timer()
        self._wait_timer = self.create_timer(self._pre_leg_wait_sec, self._on_wait_elapsed)

        kstr = ('approach-then-rotate' if kind == LegKind.APPROACH_ROTATE
                else 'rotate-180 then follow' if kind == LegKind.ROTATE else 'start')
        self.get_logger().info(
            f'Pre-leg wait {self._pre_leg_wait_sec:.1f}s before starting ({kstr}). '
            f'Clear the robot. (beacon + beep already ON)')

    def _on_wait_elapsed(self):
        self._cancel_wait_timer()  # one-shot
        if self._state != State.WAITING:
            return
        self._last_target_seen = self.get_clock().now()
        self._fire_leg_signal(self._pending_kind)
        self._set_state(self._pending_state)
        kstr = ('approach-then-rotate' if self._pending_kind == LegKind.APPROACH_ROTATE
                else 'rotate-180' if self._pending_kind == LegKind.ROTATE else 'start')
        self.get_logger().info(
            f'Wait elapsed -- leg started ({kstr}), target marker {self._target_id} '
            f'({self._station_name_for_id(self._target_id)}).')

    # =========================================================================
    # Subscriber callbacks
    # =========================================================================

    def _go_callback(self, msg):
        route = msg.data.strip()
        if not route:
            self.get_logger().warn('[/delivery/go] Empty station name — ignoring')
            return
        if self._state != State.IDLE:
            self.get_logger().warn(
                f'[/delivery/go] Mission already running (state {self._state}) — ignoring "{route}"')
            return
        if route not in self._name_to_id:
            self.get_logger().error(
                f'[/delivery/go] Unknown station "{route}" — no matching marker. Ignoring.')
            return

        rotate = self._rotate_on_go and (self._store_seen_count > 0)
        kind = LegKind.APPROACH_ROTATE if rotate else LegKind.START
        self._route_name = route

        # Beacon + beep ON immediately (outbound leg), before the pre-leg wait.
        self._mission_signal(True)
        self.get_logger().info('[Mission] Beacon ON + Beep START (outbound leg)')

        self._schedule_leg(self._name_to_id[route], kind, State.OUTBOUND)
        self.get_logger().info(
            f'Mission QUEUED -> "{route}" (marker {self._target_id}). '
            f'store_seen={self._store_seen_count} -> '
            f'{"APPROACH-then-ROTATE then follow" if rotate else "START (no rotate)"} '
            f'(after {self._pre_leg_wait_sec:.1f}s wait).')

    def _unloaded_callback(self, _msg):
        if self._state != State.ARRIVED:
            self.get_logger().warn(
                f'[/delivery/unloaded] Ignored — state is {self._state} (must be ARRIVED)')
            return

        rotate = self._rotate_on_unloaded
        kind = LegKind.APPROACH_ROTATE if rotate else LegKind.START

        self.get_logger().info('[/delivery/unloaded] received — returning to Store')

        # Beacon + beep ON for the return leg.
        self._mission_signal(True)
        self.get_logger().info('[Mission] Beacon ON + Beep START (return leg)')

        self._schedule_leg(self._store_id, kind, State.RETURNING)
        self.get_logger().info(
            f'RETURNING QUEUED -> Store (marker {self._store_id}). '
            f'{"APPROACH-then-ROTATE then follow" if rotate else "START (no rotate)"} '
            f'(after {self._pre_leg_wait_sec:.1f}s wait).')

    # =========================================================================
    # Per-frame mission logic
    # =========================================================================

    def _process_mission_detection(self, ids, now):
        if self._state not in (State.OUTBOUND, State.RETURNING, State.CONFIRMING):
            return
        if self._target_id < 0:
            return

        target_visible = self._target_id in ids

        # CONFIRMING: robot is HELD, waiting to distinguish occlusion vs arrival.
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
        reached = self._station_name_for_id(self._target_id)

        if self._pre_confirm_state == State.OUTBOUND:
            self._target_id = -1
            self._target_armed = False
            self._consecutive_target_frames = 0
            self._set_state(State.ARRIVED)

            self._mission_signal(False)
            self.get_logger().info('[Mission] ARRIVED — Beacon OFF, Beep STOP')

            announcement = self._format_route(self._arrival_announcement, self._route_name)
            self._tts_say(announcement)
            self.get_logger().info(f'[Mission] Announcement queued: "{announcement}"')

            self.get_logger().info('[Mission] ARRIVED — pulsing arrival beacon (pin32)')
            self._pulse_pin32_async()

            self.get_logger().info(
                f'Confirm window elapsed at "{reached}" — arrival committed. '
                f'Awaiting /delivery/unloaded.')
        else:  # came from RETURNING
            self._target_id = -1
            self._target_armed = False
            self._consecutive_target_frames = 0
            self._route_name = ''
            self._store_seen_count += 1
            self._set_state(State.IDLE)

            self._mission_signal(False)
            self.get_logger().info('[Mission] Return complete — back home. Beacon OFF, Beep STOP')
            self._tts_say(self._return_announcement)
            self.get_logger().info(f'[Mission] Announcement queued: "{self._return_announcement}"')

            self.get_logger().info(
                f'Confirm window elapsed back at Store — mission complete, IDLE. '
                f'store_seen={self._store_seen_count}')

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