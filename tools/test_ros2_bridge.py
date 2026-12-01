#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 elidot
"""Unit & integration tests for tools/ros2_qnx_bridge.py (128-byte binary frame parity, UDP->ROS2 publishers, live supervisor E2E)."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import types
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import ros2_qnx_bridge as bridge  # noqa: E402


class Ros2QnxBridgeTest(unittest.TestCase):
    def test_128_byte_pack_decode_and_crc_guard(self):
        raw = bridge.pack_frame({
            "flags": 0x03,
            "seq": 17,
            "episode": 1004,
            "timestamp_ns": 5_000_000,
            "release_latency_ns": 14_200,
            "pusher_xy": (0.045, -0.19),
            "desired_xy": (0.055, -0.17),
            "safe_xy": (0.021, -0.21),
            "obj_xy": (0.12, -0.02, -0.12, -0.02),
            "goal_xy": (0.25, 0.20, -0.25, 0.20),
            "min_clearance_m": 0.0065,
            "compute_us": 2.4,
            "shield_interventions": 5,
            "robot_reconnects": 1,
            "shield_reason_mask": 0x04,
            "arm_id": 2,
            "strategy_id": 2,
            "failure_mode": 4,
            "subtask_id": 0,
            "attempt": 1,
            "policy_kind": 1,
            "tick": 88,
        })
        self.assertEqual(len(raw), 128)
        d = bridge.decode_frame(raw)
        self.assertEqual(d["seq"], 17)
        self.assertEqual(d["episode"], 1004)
        self.assertEqual(d["tick"], 88)
        self.assertEqual(d["arm"], "corr_aware_retry")
        self.assertEqual(d["strategy"], "relocalize")
        self.assertEqual(d["failure_mode"], "off_axis_drift")
        self.assertEqual(d["policy"], "tiny_mlp_fp32")
        self.assertEqual(d["attempt"], 1)
        self.assertEqual(d["shield_interventions"], 5)
        self.assertEqual(d["robot_reconnects"], 1)
        self.assertTrue(d["shield_intervened"])

        ros_msg = bridge.to_ros2_diagnostic(d)
        self.assertEqual(ros_msg["topic"], "/relmw/diagnostics")
        self.assertEqual(ros_msg["pose_topic"], "/relmw/pose")
        self.assertEqual(ros_msg["status"]["hardware_id"], "qnx80_relmw_cell")

        # Flip 1 bit -> ValueError on CRC-32
        bad = bytearray(raw)
        bad[50] ^= 0x80
        with self.assertRaises(ValueError):
            bridge.decode_frame(bytes(bad))

    def test_decode_binary_file_cli(self):
        with tempfile.TemporaryDirectory() as td:
            bpath = os.path.join(td, "sample.bin")
            with open(bpath, "wb") as fh:
                for k in range(5):
                    fh.write(bridge.pack_frame({"seq": k, "episode": 1000, "tick": k * 5, "shield_interventions": k}))
            proc = subprocess.run(
                [sys.executable, os.path.join(ROOT, "tools", "ros2_qnx_bridge.py"), "decode", "--bin", bpath],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rows = [json.loads(line) for line in proc.stdout.strip().splitlines()]
            self.assertEqual(len(rows), 5)
            self.assertEqual([r["seq"] for r in rows], [0, 1, 2, 3, 4])

    def test_live_udp_listener(self):
        rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        rx.bind(("127.0.0.1", 0))
        port = rx.getsockname()[1]
        rx.close()

        out_lines = []

        def run_listener():
            out_lines.extend(bridge.listen_udp("127.0.0.1", port, max_frames=3, timeout_s=3.0))

        th = threading.Thread(target=run_listener, daemon=True)
        th.start()

        tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        import time
        time.sleep(0.08)
        for k in range(3):
            tx.sendto(bridge.pack_frame({"seq": 10 + k, "tick": k, "episode": 1010}), ("127.0.0.1", port))
        tx.close()
        th.join(timeout=3.0)
        self.assertEqual(len(out_lines), 3)
        self.assertEqual([r["seq"] for r in out_lines], [10, 11, 12])

    def test_udp_to_ros2_publishers_and_supervisor_e2e(self):
        # 1) Install an in-memory rclpy/diagnostic_msgs/geometry_msgs stub to verify exact ROS 2 publisher
        #    topics (/relmw/diagnostics, /relmw/pose) and message payloads end-to-end over UDP.
        published = {"/relmw/diagnostics": [], "/relmw/pose": []}
        created_nodes = []

        class FakeStamp:
            sec = 10
            nanosec = 20

        class FakeTime:
            def to_msg(self):
                return FakeStamp()

        class FakeClock:
            def now(self):
                return FakeTime()

        class FakeHeader:
            def __init__(self):
                self.stamp = None
                self.frame_id = ""

        class FakeKeyValue:
            def __init__(self, key="", value=""):
                self.key = key
                self.value = value

        class FakeDiagnosticStatus:
            OK = b"\x00"
            WARN = b"\x01"
            ERROR = b"\x02"

            def __init__(self):
                self.level = self.OK
                self.name = ""
                self.message = ""
                self.hardware_id = ""
                self.values = []

        class FakeDiagnosticArray:
            def __init__(self):
                self.header = FakeHeader()
                self.status = []

        class FakePoint:
            def __init__(self):
                self.x = 0.0
                self.y = 0.0
                self.z = 0.0

        class FakeQuat:
            def __init__(self):
                self.w = 1.0

        class FakePose:
            def __init__(self):
                self.position = FakePoint()
                self.orientation = FakeQuat()

        class FakePoseStamped:
            def __init__(self):
                self.header = FakeHeader()
                self.pose = FakePose()

        class FakePublisher:
            def __init__(self, msg_type, topic, qos):
                self.msg_type = msg_type
                self.topic = topic
                self.qos = qos

            def publish(self, msg):
                published[self.topic].append(msg)

        class FakeNode:
            def __init__(self, name):
                self.name = name
                self.destroyed = False

            def create_publisher(self, msg_type, topic, qos):
                return FakePublisher(msg_type, topic, qos)

            def get_clock(self):
                return FakeClock()

            def destroy_node(self):
                self.destroyed = True

        fake_state = {"ok": False}

        def fake_ok():
            return fake_state["ok"]

        def fake_init():
            fake_state["ok"] = True

        def fake_shutdown():
            fake_state["ok"] = False

        def fake_create_node(name):
            n = FakeNode(name)
            created_nodes.append(n)
            return n

        rclpy_mod = types.ModuleType("rclpy")
        rclpy_mod.ok = fake_ok
        rclpy_mod.init = fake_init
        rclpy_mod.shutdown = fake_shutdown
        rclpy_mod.create_node = fake_create_node

        diag_pkg = types.ModuleType("diagnostic_msgs")
        diag_msg = types.ModuleType("diagnostic_msgs.msg")
        diag_msg.DiagnosticArray = FakeDiagnosticArray
        diag_msg.DiagnosticStatus = FakeDiagnosticStatus
        diag_msg.KeyValue = FakeKeyValue

        geom_pkg = types.ModuleType("geometry_msgs")
        geom_msg = types.ModuleType("geometry_msgs.msg")
        geom_msg.PoseStamped = FakePoseStamped

        saved = {k: sys.modules.get(k) for k in ("rclpy", "diagnostic_msgs", "diagnostic_msgs.msg", "geometry_msgs", "geometry_msgs.msg")}
        sys.modules["rclpy"] = rclpy_mod
        sys.modules["diagnostic_msgs"] = diag_pkg
        sys.modules["diagnostic_msgs.msg"] = diag_msg
        sys.modules["geometry_msgs"] = geom_pkg
        sys.modules["geometry_msgs.msg"] = geom_msg

        try:
            rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            rx.bind(("127.0.0.1", 0))
            port = rx.getsockname()[1]
            rx.close()

            # Check if a compiled relmw_supervisor binary is available for full C++ -> Python UDP E2E
            sup_bin = os.environ.get("RELMW_SUPERVISOR_BIN")
            if not sup_bin:
                for cand in (
                    os.path.join(os.getcwd(), "relmw_supervisor"),
                    os.path.join(ROOT, "build-host", "relmw_supervisor"),
                    os.path.join(ROOT, "build-sim", "relmw_supervisor"),
                ):
                    if os.path.isfile(cand) and os.access(cand, os.X_OK):
                        sup_bin = cand
                        break

            out_frames = []
            want = 5 if sup_bin else 2

            def run_bridge():
                out_frames.extend(bridge.listen_udp("127.0.0.1", port, max_frames=want, timeout_s=6.0, use_ros2=True))

            th = threading.Thread(target=run_bridge, daemon=True)
            th.start()
            time.sleep(0.10)

            if sup_bin:
                with tempfile.TemporaryDirectory(dir="/tmp") as td:
                    proc = subprocess.run(
                        [
                            sup_bin, "--episodes", "1", "--period-us", "500", "--sched", "other",
                            "--policy", "mlp", "--preset", "medical_vial", "--shield",
                            "--mount", os.path.join(td, "m"),
                            "--telemetry-udp", f"127.0.0.1:{port}",
                        ],
                        capture_output=True, text=True, timeout=15, check=False,
                    )
                    self.assertEqual(proc.returncode, 0, proc.stderr)
            else:
                tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                for k in range(want):
                    tx.sendto(
                        bridge.pack_frame({
                            "seq": k, "episode": 1000, "tick": k,
                            "flags": bridge.FLAG_SHIELD_ENABLED | bridge.FLAG_SHIELD_INTERVENED,
                            "pusher_xy": (0.015 * (k + 1), -0.19),
                            "shield_interventions": k + 1,
                        }),
                        ("127.0.0.1", port),
                    )
                tx.close()

            th.join(timeout=6.0)
            self.assertEqual(len(out_frames), want)
            self.assertEqual(len(published["/relmw/diagnostics"]), want)
            self.assertEqual(len(published["/relmw/pose"]), want)
            self.assertEqual(len(created_nodes), 1)
            self.assertTrue(created_nodes[0].destroyed)
            self.assertFalse(fake_state["ok"])

            d0 = published["/relmw/diagnostics"][0]
            p0 = published["/relmw/pose"][0]
            self.assertEqual(d0.status[0].name, "relmw_qnx_supervisor")
            self.assertEqual(d0.status[0].hardware_id, "qnx80_relmw_cell")
            kv = {x.key: x.value for x in d0.status[0].values}
            self.assertEqual(kv["episode"], str(out_frames[0]["episode"]))
            self.assertEqual(p0.header.frame_id, "cell_table")
            self.assertAlmostEqual(p0.pose.position.x, out_frames[0]["pusher_xy"][0], places=4)
            self.assertAlmostEqual(p0.pose.position.y, out_frames[0]["pusher_xy"][1], places=4)
        finally:
            for k, v in saved.items():
                if v is None:
                    sys.modules.pop(k, None)
                else:
                    sys.modules[k] = v


if __name__ == "__main__":
    unittest.main()
