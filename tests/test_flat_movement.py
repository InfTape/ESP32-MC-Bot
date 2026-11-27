"""Host-side regression tests for the protocol-774 flat-ground movement model."""

from __future__ import annotations

import math
import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MOVEMENT_PHYSICS = (ROOT / "main" / "app" / "movement_physics.hpp").read_text(encoding="utf-8")
BOT_CONTROL = (ROOT / "main" / "app" / "bot_control.cpp").read_text(encoding="utf-8")
MC_CONNECTION = (ROOT / "main" / "protocol" / "mc_connection.cpp").read_text(encoding="utf-8")
PROTOCOL_IDS = (ROOT / "main" / "protocol" / "protocol_ids.hpp").read_text(encoding="utf-8")


def cpp_double(name: str) -> float:
    match = re.search(
        rf"constexpr\s+double\s+{re.escape(name)}\s*=\s*([0-9.eE+-]+)\s*;",
        MOVEMENT_PHYSICS,
    )
    if match is None:
        raise AssertionError(f"could not find constexpr double {name}")
    return float(match.group(1))


ACCELERATION = cpp_double("kWalkAcceleration")
INERTIA = cpp_double("kGroundInertia")
CUTOFF = cpp_double("kMovementCutoff")


def coast_distance(speed: float) -> float:
    distance = 0.0
    for _ in range(32):
        if abs(speed) < CUTOFF:
            break
        distance += speed
        speed *= INERTIA
    return distance


def simulate_walk(target: float) -> tuple[float, int]:
    speed = 0.0
    remaining = target
    moved = 0.0

    for tick in range(1, 1001):
        if abs(speed) < CUTOFF:
            speed = 0.0

        stop_now = coast_distance(speed)
        accelerated = speed + ACCELERATION
        press_once = accelerated + coast_distance(accelerated * INERTIA)
        forward = abs(remaining - press_once) < abs(remaining - stop_now)

        if forward:
            speed = accelerated
        moved += speed
        remaining -= speed
        speed *= INERTIA

        if not forward and abs(speed) < CUTOFF:
            return moved, tick

    raise AssertionError("walk controller did not settle within 1000 ticks")


class FlatMovementTest(unittest.TestCase):
    def test_vanilla_launch_curve(self) -> None:
        expected = [
            0.098000004887581,
            0.151508013771296,
            0.180723390015247,
            0.196674987297264,
            0.205384560424885,
            0.210139987904922,
        ]
        speed = 0.0
        actual = []
        for _ in expected:
            speed += ACCELERATION
            actual.append(speed)
            speed *= INERTIA
        for got, want in zip(actual, expected):
            self.assertTrue(math.isclose(got, want, abs_tol=1e-12))

    def test_walks_settle_near_representable_endpoint(self) -> None:
        for target in (0.25, 0.5, 1.0, 2.0, 5.0, 10.0, 32.0):
            with self.subTest(target=target):
                moved, ticks = simulate_walk(target)
                self.assertLess(abs(moved - target), 0.11)
                self.assertLess(ticks, 200)

    def test_protocol_774_tick_packets_and_order(self) -> None:
        self.assertRegex(PROTOCOL_IDS, r"kProtocolVersion\s*=\s*774\s*;")
        self.assertRegex(PROTOCOL_IDS, r"ClientTickEnd\s*=\s*12\s*;")
        self.assertRegex(PROTOCOL_IDS, r"PlayerInput\s*=\s*42\s*;")

        body = MC_CONNECTION[
            MC_CONNECTION.index("void MinecraftConnection::SendMovementTick") :
            MC_CONNECTION.index("void MinecraftConnection::StepMove")
        ]
        self.assertLess(body.index("PlayServerbound::PlayerInput"), body.index("StepMove("))
        self.assertLess(body.index("StepMove("), body.index("PlayServerbound::ClientTickEnd"))

        self.assertRegex(
            BOT_CONTROL,
            r"(?s)if \(walk_first_tick\).*?"
            r"TickUnderLock\(account, 0, true, 0\.0, 0\.0, 0\.0,\s*"
            r"true, &walk_yaw\)",
        )


if __name__ == "__main__":
    unittest.main()
