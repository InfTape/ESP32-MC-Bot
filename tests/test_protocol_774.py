"""Static regression checks for the Minecraft Java 1.21.11 protocol tables."""

from __future__ import annotations

import json
import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MC_PROTOCOL = (ROOT / "main" / "mc_protocol.cpp").read_text(encoding="utf-8")
MC_PROTOCOL_HEADER = (ROOT / "main" / "mc_protocol.hpp").read_text(encoding="utf-8")
SLOT_READER = (ROOT / "main" / "slot_reader.cpp").read_text(encoding="utf-8")
ITEM_NAMES = (ROOT / "main" / "item_names.inc").read_text(encoding="utf-8")
BLOCK_STATES = (ROOT / "main" / "block_states.inc").read_text(encoding="utf-8")
BLOCK_MAP = (ROOT / "main" / "block_map.js").read_text(encoding="utf-8")


def namespace_constants(namespace: str) -> dict[str, int]:
    match = re.search(
        rf"namespace {re.escape(namespace)} \{{(?P<body>.*?)\n\}}",
        MC_PROTOCOL,
        re.DOTALL,
    )
    if match is None:
        raise AssertionError(f"namespace {namespace} not found")
    return {
        name: int(value)
        for name, value in re.findall(
            r"constexpr\s+std::int32_t\s+(\w+)\s*=\s*(\d+)\s*;",
            match.group("body"),
        )
    }


class Protocol774Test(unittest.TestCase):
    def test_protocol_number(self) -> None:
        self.assertRegex(MC_PROTOCOL_HEADER, r"kProtocolVersion\s*=\s*774\s*;")

    def test_spawn_confirmation_uses_authoritative_ground_state(self) -> None:
        position_handler = MC_PROTOCOL[
            MC_PROTOCOL.index("if (pid == PacketId::PlayClientbound::PlayerPosition)") :
            MC_PROTOCOL.index("if (pid == PacketId::PlayClientbound::Login)")
        ]
        self.assertIn("confirm.push_back(on_ground_ ? 0x01 : 0x00)",
                      position_handler)

    def test_play_clientbound_ids(self) -> None:
        self.assertEqual(
            namespace_constants("PlayClientbound"),
            {
                "AddEntity": 1,
                "ChunkBatchFinished": 11,
                "ChunkBatchStart": 12,
                "ContainerSetContent": 18,
                "ContainerSetSlot": 20,
                "Disconnect": 32,
                "EntityPositionSync": 35,
                "KeepAlive": 43,
                "LevelChunkWithLight": 44,
                "Login": 48,
                "MoveEntityPos": 51,
                "MoveEntityPosRot": 52,
                "MoveEntityRot": 54,
                "Ping": 59,
                "PlayerPosition": 70,
                "RemoveEntities": 75,
                "RotateHead": 81,
                "SetHeldSlot": 103,
                "SetPlayerInventory": 106,
                "SetTitleSubtitle": 110,
                "SetTitleText": 112,
                "StartConfiguration": 116,
                "TeleportEntity": 123,
            },
        )

    def test_play_serverbound_ids(self) -> None:
        self.assertEqual(
            namespace_constants("PlayServerbound"),
            {
                "AcceptTeleportation": 0,
                "ChatCommand": 6,
                "ChatPacket": 8,
                "ChunkBatchReceived": 10,
                "ClientTickEnd": 12,
                "ConfigurationAcknowledged": 15,
                "Interact": 25,
                "KeepAlive": 27,
                "MovePlayerPos": 29,
                "MovePlayerPosRot": 30,
                "MovePlayerRot": 31,
                "MovePlayerStatusOnly": 32,
                "PingRequest": 37,
                "PlayerInput": 42,
                "PlayerLoaded": 43,
                "Pong": 44,
                "SetCarriedItem": 52,
                "Swing": 60,
                "UseItemOn": 63,
                "UseItem": 64,
            },
        )

    def test_component_registry_was_rebased_to_104_entries(self) -> None:
        self.assertIn("adds > 104", SLOT_READER)
        self.assertIn("removes > 104", SLOT_READER)
        self.assertRegex(SLOT_READER, r"case 56: case 58:.*entity_data")
        self.assertRegex(SLOT_READER, r"case 68: \{.*ResolvableProfile")

    def test_generated_registry_tables(self) -> None:
        self.assertRegex(ITEM_NAMES, r"kItemNameCount\s*=\s*1505\s*;")
        self.assertRegex(BLOCK_STATES, r"kBlockCount\s*=\s*1166\s*;")
        self.assertRegex(BLOCK_STATES, r"kBlockStateMax\s*=\s*29670\s*;")

        payload = re.search(r"const BLOCK_MAP=(.*);", BLOCK_MAP)
        self.assertIsNotNone(payload)
        block_map = json.loads(payload.group(1))
        self.assertEqual(len(block_map), 1166)
        self.assertEqual(block_map[0], [0, "air"])
        self.assertEqual(block_map[-1], [29670, "firefly_bush"])


if __name__ == "__main__":
    unittest.main()
