# TROV — Line-Following Delivery Robot Stack

TROV is a ROS 2 (Humble) stack for an autonomous indoor **delivery robot**. The
robot drives along a lane painted as **two red lines** on the floor, uses
**ArUco markers** mounted at each location as station landmarks, and runs a
**multi-stop delivery mission**: an operator queues up one or more stops from a
web UI, and the robot drives out to them in order, announces each arrival, waits
to be unloaded, and returns to the store.

The chassis is a **skid-steer** vehicle (it can drive forward/back **or** spin in
place, never both at once) flown by an ArduPilot flight controller, commanded
over MAVROS by overriding its RC channels. Vision comes from an Intel RealSense
camera (color + depth). The whole thing runs on an NVIDIA Tegra (Jetson).

---

## The four programs

| File | Package | Language | Role |
|------|---------|----------|------|
| `aruco_station_detector.py` | `line_follower` | Python (rclpy) | **Mission brain** — marker detection + delivery state machine + all operator signalling |
| `line_follower_node.cpp` | `line_follower` | C++ (rclcpp) | **Lane-keeping driver** — red-line PID follower, 180° spins, collision avoidance |
| `line_follower_bridge.cpp` | `cpp_pubsub` | C++ (rclcpp) | **RC bridge** — converts `/cmd_vel` into MAVROS RC overrides *(from a separate repository)* |
| `trov_bringup.sh` | — | Bash | **Launcher** — brings the whole stack up in order and tears it all down if anything dies |

> **Note:** `line_follower_bridge.cpp` comes from a **different repository**
> (`cpp_pubsub`) and is included here only so the data flow makes sense. The
> other three files belong to the `line_follower` package.

---

## How the pieces fit together

```
                 RealSense camera
          (color image_raw + depth image_rect_raw)
                        │
            ┌───────────┴────────────┐
            ▼                        ▼
 ┌──────────────────────┐   ┌──────────────────────┐
 │ aruco_station_detector│   │  red_line_follower    │
 │  (mission brain)      │   │  (lane-keeping)       │
 │                       │   │                       │
 │  • detects markers    │──▶│  /line_follower/start │
 │  • runs trip FSM      │   │  /...stop             │
 │  • beacon/beep/voice  │   │  /...rotate_180       │
 │  • arrival pulse      │   │  /...approach_then_   │
 │                       │   │        rotate         │
 └──────────┬────────────┘   └───────────┬───────────┘
            │  /delivery/status                 │ /cmd_vel (Twist)
            │  /delivery/available_routes       │ /bridge/rotate_in_place (Bool)
            ▼                                    ▼
   ┌─────────────────┐             ┌──────────────────────────┐
   │  Web UI          │             │ line_follower_rc_bridge   │
   │ (via rosbridge)  │             │  (Twist → RC PWM)         │
   └─────────────────┘             └────────────┬─────────────┘
                                                 │ /mavros/rc/override
                                                 ▼
                                            MAVROS / ArduPilot
                                            (skid-steer chassis)
```

The **brain** decides *where* to go and tells the **follower** *how* to move with
four simple `Empty` trigger topics. The follower turns vision into `/cmd_vel`.
The **bridge** turns `/cmd_vel` into the RC PWM signals the flight controller
understands. A web UI talks to the brain over `rosbridge`.

---

## 1. `aruco_station_detector.py` — the mission brain

This is a Python port of an earlier C++ detector, rewritten in Python so it could
reuse the working `gpiod` v2 GPIO path (the C++ libgpiod on this board is v1 and
wouldn't build). It does two jobs at once.

### Marker detection
Reads the RealSense color stream and detects **ArUco `DICT_4X4_250`** markers
every frame. Image bytes are converted to a NumPy array by hand — `cv_bridge` is
deliberately avoided because of an ABI mismatch with the custom OpenCV build. Each
marker ID maps to a named station:

| ID | Station | | ID | Station |
|----|---------|---|----|---------|
| 0 | Store | | 8 | Enclosure_6 |
| 2 | Enclosure_9 | | 10 | Room_5 |
| 4 | Enclosure_8 | | 12 | Room_4 |
| 6 | Enclosure_7 | | 14 | Room_3 |

Markers **100** and **101** are special *direction beacons* near the store (see
below), and ID **3** is treated as the Store / return point.

### Delivery mission state machine
The node runs the full multi-stop trip logic. It assumes **even-side geometry**:
marker IDs increase with distance from the store. The flow is:

1. **Queue** — the UI publishes `/delivery/stop_request` (a station name) one or
   more times. Stops fill `current_trip` (capped at 5); overflow and duplicates
   spill into an unbounded `future_trip` FIFO.
2. **Start** — the UI publishes `/delivery/start`. The node sorts the trip
   **descending** and does a **direction check**: it creeps forward looking for
   beacon **100** (facing the even side — correct) or **101** (facing the wrong
   way — approach-then-rotate to flip). If no beacon appears within a time budget
   it **stops and holds** as a safe fallback.
3. **Outbound** — drives to the **highest** marker ID, servicing nothing on the
   way.
4. **Service the max** — stops, announces arrival, pulses the arrival beacon,
   waits for `/delivery/continue`, then flips 180° to begin the return.
5. **Return** — stops at each remaining ID in **descending** order, waiting for
   `/delivery/continue` between stops. A live stop request during the return is
   accepted only if it's still physically ahead (below the return frontier);
   otherwise it goes to `future_trip`.
6. **Home** — reaches the Store, moves up to 5 stops from the front of
   `future_trip` into a fresh trip, and waits for the next `/delivery/start`.

An **arrival-confirm hold** wraps every arrival: when the target marker leaves
view, the robot holds briefly to distinguish a real arrival from a momentary
occlusion (marker reappears → resume; timeout → commit arrival).

The trip-queue rules live in a small, ROS-free `TripManager` class so they can be
unit-tested on their own.

### Operator signalling (also owned by this node)
| Signal | Mechanism | When |
|--------|-----------|------|
| **Beacon light** | GPIO16, held HIGH by a persistent `gpiod` v2 thread | ON while moving, OFF on arrival |
| **Beep** | continuous loop of `beep_cut.mp3` via `sox play` | ON while moving, OFF on arrival |
| **Voice** | offline TTS (`espeak` → `play`), no network | announces "Arrived at …, please unload" / "Arrived at store" |
| **Arrival pulse** | GPIO32 pulsed N times via a Bool topic | on outbound-stop arrival |

### Key topics
**Subscribes:** color image, `/delivery/stop_request` (String), `/delivery/start`,
`/delivery/continue`, `/delivery/flush_future` (Empty).
**Publishes to the follower:** `/line_follower/start`, `/line_follower/stop`,
`/line_follower/rotate_180`, `/line_follower/approach_then_rotate` (all Empty).
**Publishes for the UI/hardware:** `detected_station`, `aruco_debug_image`,
`/delivery/status` and `/delivery/available_routes` (latched JSON),
`gpio_pin16_control`, `gpio_pin32_control` (Bool).

---

## 2. `line_follower_node.cpp` — the lane-keeping driver

A two-red-line lane-keeping controller. The camera runs at ~30 Hz, but the
control loop (PID + `/cmd_vel` publish) runs on its own **60 Hz** timer,
decoupled from image arrival: the image callback only updates shared state, and
the timer reads that state and publishes `Twist` every tick.

### Run modes
Flipped by the four `Empty` topics from the brain, held as an atomic:

- **STOPPED** — publishes nothing on `/cmd_vel`, so the bridge hands control back
  to the physical RC.
- **FOLLOWING** — normal lane-keeping via PID on the red lane center.
- **APPROACHING** — like following, but the lane-center *target* is biased toward
  the side a **yellow line** is on (the yellow line marks the *safe* side to spin
  toward). Used before a 180° turn so the chassis drifts clear of the hazard side
  first. Yellow is used *only* to pick the bias direction, never to follow.
- **SETTLING** — a fixed dead-stop pause so the chassis physically halts before
  spinning (no encoders, so it's a timed halt).
- **ROTATING** — spin in place. The node stops publishing `/cmd_vel` and instead
  publishes a Bool on `/bridge/rotate_in_place`. The spin ends when the camera
  **re-acquires both red lines after first losing them** (that geometry only
  happens near 180°), subject to a minimum-time floor and a maximum-time
  fail-safe. Success → auto-FOLLOWING; timeout → HOLD and log an error rather
  than drive blindly.

### Lane detection
For each frame it builds an HSV red mask (two hue ranges, since red wraps the hue
circle), finds contours, filters by area/aspect/elongation, and splits them into
a **left** and **right** line around a running split estimate. The lane center is
the midpoint of the two lines (or one line offset by the estimated lane width if
only one is visible), smoothed over time. The red mask pipeline runs on **CUDA**
if a GPU-enabled OpenCV is present, otherwise on CPU.

### Collision avoidance
Uses the raw depth image (16UC1, millimetres). It scans a configurable horizontal
band in front of the robot, keeps only valid readings (the sensor's sub-0.4 m
blind-zone zeros are ignored by design), and if enough pixels are closer than the
stop distance it **freezes forward motion** while keeping steering active — so the
robot stays lined up on the lane and auto-resumes the instant the path clears.

**Subscribes:** color image, depth image, the four Empty command topics, collision
enable (Bool).
**Publishes:** `/cmd_vel` (Twist), `/bridge/rotate_in_place` (Bool),
`/line_follower/debug_image`.

---

## 3. `line_follower_bridge.cpp` — the RC bridge *(external repo)*

Converts `/cmd_vel` (Twist) into `/mavros/rc/override` for the skid-steer chassis.
Because the robot can only translate **or** rotate, this is an **"Option B"
stop-and-turn** bridge:

- If steering `|angular.z|` exceeds a threshold **and stays there long enough**
  (debounced to reject noise spikes), the robot stops translating and **rotates
  in place** until the correction shrinks.
- Otherwise, if `linear.x > 0`, it drives straight forward.
- Otherwise it holds neutral.

Rotation always wins over forward, and a short neutral "settle" is inserted when
switching between forward and rotate so the chassis stops before changing motion
type.

It also handles the follower's **180° spin flag** out-of-band: while
`/bridge/rotate_in_place` is `true` **and fresh**, the bridge drives the steer
channel to a fixed spin PWM, bypassing the `/cmd_vel` watchdog (the follower is
intentionally silent on `/cmd_vel` during a spin). The staleness check means a
crashed follower can't leave the robot spinning forever.

Safety precedence in its control loop:
`RC-alive & armed gates → arm-warmup → 180-spin flag → cmd_vel watchdog →
Option-B conversion`. The **arm channel is never overridden** — arming/disarming
always stays with the physical remote — and every disarmed→armed edge triggers a
neutral warmup hold so the robot never lurches the instant it's armed.

**Subscribes:** `/cmd_vel`, `/bridge/rotate_in_place`, `/mavros/state`,
`/mavros/rc/in`.
**Publishes:** `/mavros/rc/override`.

---

## 4. `trov_bringup.sh` — the launcher

Brings the whole stack up **in order, 3 seconds apart**, and supervises it:

- Every node's stdout/stderr is streamed live to the terminal (prefixed with
  `[name]`) **and** written to `/data/trov_ws/logs/<name>.log`.
- **Fail-fast:** if a node dies during its 3 s settle window (bad package name,
  busy serial port, etc.), the whole bringup aborts.
- **Watchdog:** if *any* node dies later, the entire stack is torn down.
- **Ctrl+C** (or a kill of the script) cleanly SIGINTs every node, then SIGKILLs
  any stragglers.

Launch order:

1. `mavros` — `ros2 run mavros mavros_node` (FCU on `serial://ttyACM0:57600`)
2. `realsense` — `ros2 launch realsense2_camera rs_launch.py`
3. `line_follower` — `ros2 run line_follower line_follower_node`
4. `aruco_station_detector` — `ros2 run line_follower aruco_station_detector.py`
5. `line_follower_bridge` — `ros2 run cpp_pubsub line_follower_bridge`
6. `rosbridge` — `ros2 launch rosbridge_server rosbridge_websocket_launch.xml`

### Usage
```bash
chmod +x trov_bringup.sh
./trov_bringup.sh
```

---

## Operator / UI command reference

Once the stack is up, a delivery trip is driven entirely through these topics
(typically from the web UI over rosbridge):

| Topic | Type | Purpose |
|-------|------|---------|
| `/delivery/stop_request` | `std_msgs/String` | Queue a stop by station name |
| `/delivery/start` | `std_msgs/Empty` | Launch the queued trip |
| `/delivery/continue` | `std_msgs/Empty` | Leave the current stop, advance the trip |
| `/delivery/flush_future` | `std_msgs/Empty` | Clear the `future_trip` queue |
| `/delivery/status` | `std_msgs/String` (latched JSON) | Current state, phase, target, queues |
| `/delivery/available_routes` | `std_msgs/String` (latched JSON) | Selectable station names |

---

## Dependencies

- **ROS 2 Humble** + a built workspace at `/data/trov_ws`
- `mavros`, `realsense2_camera`, `rosbridge_server`
- **OpenCV** (custom build; CUDA-enabled OpenCV optional for the follower's GPU
  mask path)
- Python: `rclpy`, `numpy`, `opencv-python` (cv2), and `gpiod` (v2 API) for the
  beacon
- System tools for signalling: `sox` (`play`) and `espeak`
- A sound file at `/data/trov_ws/beep_cut.mp3`

## Hardware notes

- **GPIO16** (chip `/dev/gpiochip1`, line 9) drives the beacon light directly via
  `gpiod` v2; a Bool topic fallback exists if direct GPIO is unavailable.
- **GPIO32** is pulsed on arrival via a Bool bridge topic.
- RC channel map (0-indexed): **RC1 = steer**, **RC3 = throttle**, **RC6 = arm**.
  The arm channel is always left to the physical remote.