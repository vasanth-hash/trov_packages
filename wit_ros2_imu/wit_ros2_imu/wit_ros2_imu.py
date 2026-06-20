"""
HIWONDER IM10A IMU Driver for ROS2 Humble
==========================================
Uses ALL available data from the IMU:
  0x51 — Accelerometer (m/s²) + temperature (°C)
  0x52 — Gyroscope (rad/s)
  0x53 — Euler angles (deg) → used to build orientation if no quaternion
  0x54 — Magnetometer (uT)
  0x56 — Barometer: pressure (Pa) + altitude (m)
  0x59 — Quaternion (direct from IMU Kalman filter — most accurate)

Published topics:
  imu/data          sensor_msgs/Imu          (quaternion + accel + gyro)
  imu/mag           sensor_msgs/MagneticField
  imu/temp          sensor_msgs/Temperature
  imu/pressure      sensor_msgs/FluidPressure
  imu/altitude      std_msgs/Float32

Best practice: use imu/data with quaternion from 0x59 packets.
The IMU's onboard Kalman filter fuses all 10 axes, so its quaternion
is more accurate than anything you can compute from Euler angles.
"""

import math
import serial
import struct
import time
import threading
import rclpy
from rclpy.node import Node
from sensor_msgs.msg import Imu, MagneticField, Temperature, FluidPressure
from std_msgs.msg import Float32


# ---------------------------------------------------------------------------
# PACKET PARSER
# ---------------------------------------------------------------------------

class PacketParser:
    PACKET_LEN = 11

    # Known packet types
    TYPE_ACCEL    = 0x51
    TYPE_GYRO     = 0x52
    TYPE_ANGLE    = 0x53
    TYPE_MAG      = 0x54
    TYPE_BARO     = 0x56
    TYPE_QUAT     = 0x59

    VALID_TYPES = {TYPE_ACCEL, TYPE_GYRO, TYPE_ANGLE, TYPE_MAG, TYPE_BARO, TYPE_QUAT}

    def __init__(self, logger):
        self.log = logger
        self.buf = []

        # Sensor data — always holds latest decoded values
        self.acceleration     = [0.0, 0.0, 0.0]   # m/s²
        self.angular_velocity = [0.0, 0.0, 0.0]   # rad/s
        self.angle_degree     = [0.0, 0.0, 0.0]   # degrees roll/pitch/yaw
        self.magnetometer     = [0.0, 0.0, 0.0]   # uT
        self.quaternion       = [0.0, 0.0, 0.0, 1.0]  # x y z w
        self.temperature      = 0.0                # °C
        self.pressure         = 0.0                # Pa
        self.altitude         = 0.0                # m

        self.has_quaternion = False  # True once first 0x59 packet received

    def _reset(self):
        self.buf = []

    def _checksum_ok(self):
        return (sum(self.buf[0:10]) & 0xFF) == self.buf[10]

    def _unpack(self):
        return list(struct.unpack('<hhhh', bytes(self.buf[2:10])))

    def _decode(self):
        """
        Decode a full 11-byte packet. Returns True if publish should happen.
        Publish is triggered by quaternion packet (0x59) if available,
        otherwise by angle packet (0x53).
        """
        if not self._checksum_ok():
            self.log.warn(f'[PARSER] checksum fail type=0x{self.buf[1]:02X}')
            return False

        ptype = self.buf[1]
        ints  = self._unpack()

        if ptype == self.TYPE_ACCEL:
            # ints[0..2] = ax ay az,  ints[3] = temperature raw
            self.acceleration = [ints[i] / 32768.0 * 16.0 * 9.8 for i in range(3)]
            self.temperature  = ints[3] / 100.0   # °C, 0.01°C per LSB

        elif ptype == self.TYPE_GYRO:
            # ints[0..2] = gx gy gz in °/s * (2000/32768), convert to rad/s
            self.angular_velocity = [ints[i] / 32768.0 * 2000.0 * math.pi / 180.0
                                     for i in range(3)]

        elif ptype == self.TYPE_ANGLE:
            # ints[0..2] = roll pitch yaw in degrees * (180/32768)
            self.angle_degree = [ints[i] / 32768.0 * 180.0 for i in range(3)]
            # Only use Euler→quat as fallback if we haven't seen 0x59 yet
            if not self.has_quaternion:
                self.quaternion = self._euler_to_quat(
                    self.angle_degree[0],
                    self.angle_degree[1],
                    self.angle_degree[2]
                )
                return True   # trigger publish via Euler fallback

        elif ptype == self.TYPE_MAG:
            # ints[0..2] = hx hy hz in raw counts
            # WIT protocol: divide by 1000 for Gauss, *100 for uT
            # From protocol doc: actual = raw (unit is already in 0.01 uT steps on some fw)
            # Safe approach: publish raw and let user scale. Divide by 1 keeps units as
            # "magnetometer counts" but *1e-4 converts to Gauss then *1e-4 to Tesla for ROS
            # Standard: WIT mag raw → divide by 1 → milli-Gauss, * 1e-7 → Tesla
            self.magnetometer = [ints[i] * 1e-7 for i in range(3)]  # Tesla for ROS

        elif ptype == self.TYPE_BARO:
            # ints[0..1] = pressure low word + high word (32-bit signed, unit = Pa/100)
            # ints[2..3] = altitude low word + high word (32-bit signed, unit = cm)
            pressure_raw = (ints[1] << 16) | (ints[0] & 0xFFFF)
            # treat as signed 32-bit
            if pressure_raw > 0x7FFFFFFF:
                pressure_raw -= 0x100000000
            altitude_raw = (ints[3] << 16) | (ints[2] & 0xFFFF)
            if altitude_raw > 0x7FFFFFFF:
                altitude_raw -= 0x100000000
            self.pressure = pressure_raw / 100.0   # Pa
            self.altitude = altitude_raw / 100.0   # m

        elif ptype == self.TYPE_QUAT:
            # ints[0..3] = q0 q1 q2 q3, scaled by 32768
            # WIT convention: q0=w, q1=x, q2=y, q3=z
            q = [ints[i] / 32768.0 for i in range(4)]
            # Normalise (should already be unit but floating point drift)
            norm = math.sqrt(sum(v*v for v in q))
            if norm > 1e-6:
                q = [v / norm for v in q]
            # Store as x y z w (ROS convention)
            self.quaternion     = [q[1], q[2], q[3], q[0]]
            self.has_quaternion = True
            return True   # trigger publish on quaternion packet

        return False

    @staticmethod
    def _euler_to_quat(roll_deg, pitch_deg, yaw_deg):
        r = math.radians(roll_deg)
        p = math.radians(pitch_deg)
        y = math.radians(yaw_deg)
        qx = math.sin(r/2)*math.cos(p/2)*math.cos(y/2) - math.cos(r/2)*math.sin(p/2)*math.sin(y/2)
        qy = math.cos(r/2)*math.sin(p/2)*math.cos(y/2) + math.sin(r/2)*math.cos(p/2)*math.sin(y/2)
        qz = math.cos(r/2)*math.cos(p/2)*math.sin(y/2) - math.sin(r/2)*math.sin(p/2)*math.cos(y/2)
        qw = math.cos(r/2)*math.cos(p/2)*math.cos(y/2) + math.sin(r/2)*math.sin(p/2)*math.sin(y/2)
        return [qx, qy, qz, qw]

    def feed(self, byte_val):
        """Feed one byte. Returns True when a publish-triggering packet is decoded."""
        if len(self.buf) == 0:
            if byte_val != 0x55:
                return False
            self.buf.append(byte_val)
            return False

        self.buf.append(byte_val)

        # Validate type byte
        if len(self.buf) == 2:
            if byte_val not in self.VALID_TYPES:
                self._reset()
                return False

        if len(self.buf) < self.PACKET_LEN:
            return False

        # Full packet
        try:
            result = self._decode()
        except Exception as e:
            self.log.error(f'[PARSER] decode error: {e}')
            result = False

        self._reset()
        return result


# ---------------------------------------------------------------------------
# ROS2 NODE
# ---------------------------------------------------------------------------

class IMUDriverNode(Node):

    def __init__(self):
        super().__init__('imu')

        # Parameters
        self.declare_parameter('port',      '/dev/ttyIMU')
        self.declare_parameter('baud',      57600)
        #self.declare_parameter('frame_id',  'imu_top')
        self.declare_parameter('frame_id',  'base_link')

        port     = self.get_parameter('port').value
        baud     = self.get_parameter('baud').value
        self.fid = self.get_parameter('frame_id').value

        self.parser = PacketParser(self.get_logger())

        # Publishers
        self.pub_imu      = self.create_publisher(Imu,           'imu/data',     10)
        self.pub_mag      = self.create_publisher(MagneticField, 'imu/mag',      10)
        self.pub_temp     = self.create_publisher(Temperature,   'imu/temp',     10)
        self.pub_pressure = self.create_publisher(FluidPressure, 'imu/pressure', 10)
        self.pub_altitude = self.create_publisher(Float32,       'imu/altitude', 10)

        # Covariances — set to -1 if unknown, or fill from datasheet
        # IM10A specs: pitch/roll ±0.2°, yaw ±1° (with mag calibration)
        # Accel noise: ~0.5 mg, gyro bias: ~10 °/h
        ori_var   = (0.2 * math.pi / 180.0) ** 2   # rad² per axis
        gyro_var  = (0.01 * math.pi / 180.0) ** 2  # rad²/s²
        accel_var = (0.005 * 9.8) ** 2              # (m/s²)²

        self._ori_cov   = [ori_var if i%4==0 else 0.0 for i in range(9)]
        self._gyro_cov  = [gyro_var if i%4==0 else 0.0 for i in range(9)]
        self._accel_cov = [accel_var if i%4==0 else 0.0 for i in range(9)]

        self.get_logger().info(f'IMU driver starting on {port} @ {baud} baud')
        self.get_logger().info(f'Publishing: imu/data, imu/mag, imu/temp, imu/pressure, imu/altitude')

        t = threading.Thread(target=self._serial_loop, args=(port, baud), daemon=True)
        t.start()

    # ------------------------------------------------------------------

    def _serial_loop(self, port_name, baud):
        while rclpy.ok():
            port = None
            try:
                port = serial.Serial(port=port_name, baudrate=baud, timeout=1.0)
                self.get_logger().info(f'Serial port {port_name} opened')
                self.parser._reset()
                consecutive_timeouts = 0

                while rclpy.ok():
                    try:
                        raw = port.read(1)
                    except serial.SerialException as e:
                        self.get_logger().error(f'Serial read error: {e}')
                        break
                    except Exception as e:
                        self.get_logger().error(f'Unexpected read error: {e}')
                        break

                    if not raw:
                        consecutive_timeouts += 1
                        if consecutive_timeouts >= 5:
                            self.get_logger().warn('5 consecutive read timeouts — IMU may be disconnected')
                        continue

                    consecutive_timeouts = 0

                    try:
                        if self.parser.feed(raw[0]):
                            self._publish()
                    except Exception as e:
                        self.get_logger().error(f'Parser/publish error: {e}')
                        self.parser._reset()

            except Exception as e:
                self.get_logger().error(f'Failed to open port: {e}')
            finally:
                if port and port.is_open:
                    port.close()

            self.get_logger().info('Waiting 1s to reopen port...')
            time.sleep(1.0)

    # ------------------------------------------------------------------

    def _publish(self):
        now = self.get_clock().now().to_msg()
        p   = self.parser

        # --- IMU (orientation + angular velocity + linear acceleration) ---
        imu_msg = Imu()
        imu_msg.header.stamp    = now
        imu_msg.header.frame_id = self.fid

        imu_msg.orientation.x = float(p.quaternion[0])
        imu_msg.orientation.y = float(p.quaternion[1])
        imu_msg.orientation.z = float(p.quaternion[2])
        imu_msg.orientation.w = float(p.quaternion[3])
        imu_msg.orientation_covariance = self._ori_cov

        imu_msg.angular_velocity.x = float(p.angular_velocity[0])
        imu_msg.angular_velocity.y = float(p.angular_velocity[1])
        imu_msg.angular_velocity.z = float(p.angular_velocity[2])
        imu_msg.angular_velocity_covariance = self._gyro_cov

        imu_msg.linear_acceleration.x = float(p.acceleration[0])
        imu_msg.linear_acceleration.y = float(p.acceleration[1])
        imu_msg.linear_acceleration.z = float(p.acceleration[2])
        imu_msg.linear_acceleration_covariance = self._accel_cov

        self.pub_imu.publish(imu_msg)

        # --- Magnetometer ---
        mag_msg = MagneticField()
        mag_msg.header.stamp    = now
        mag_msg.header.frame_id = self.fid
        mag_msg.magnetic_field.x = float(p.magnetometer[0])
        mag_msg.magnetic_field.y = float(p.magnetometer[1])
        mag_msg.magnetic_field.z = float(p.magnetometer[2])
        mag_msg.magnetic_field_covariance = [0.0] * 9  # unknown
        self.pub_mag.publish(mag_msg)

        # --- Temperature ---
        temp_msg = Temperature()
        temp_msg.header.stamp    = now
        temp_msg.header.frame_id = self.fid
        temp_msg.temperature     = float(p.temperature)
        temp_msg.variance        = 0.0
        self.pub_temp.publish(temp_msg)

        # --- Pressure (only if barometer packet has been received) ---
        if p.pressure > 0.0:
            pres_msg = FluidPressure()
            pres_msg.header.stamp    = now
            pres_msg.header.frame_id = self.fid
            pres_msg.fluid_pressure  = float(p.pressure)
            pres_msg.variance        = 0.0
            self.pub_pressure.publish(pres_msg)

            alt_msg       = Float32()
            alt_msg.data  = float(p.altitude)
            self.pub_altitude.publish(alt_msg)


# ---------------------------------------------------------------------------
# MAIN
# ---------------------------------------------------------------------------

def main():
    rclpy.init()
    node = IMUDriverNode()
    try:
        rclpy.spin(node)
    except KeyboardInterrupt:
        pass
    node.destroy_node()
    rclpy.shutdown()


if __name__ == '__main__':
    main()
