"""Static and architectural checks for protocol 774 tables and module decoupling."""

from __future__ import annotations

import json
import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PROTOCOL_IDS = (ROOT / "main" / "protocol" / "protocol_ids.hpp").read_text(encoding="utf-8")
MC_CONNECTION_H = (ROOT / "main" / "protocol" / "mc_connection.hpp").read_text(encoding="utf-8")
MC_CONNECTION = (ROOT / "main" / "protocol" / "mc_connection.cpp").read_text(encoding="utf-8")
MC_PROXY_H = (ROOT / "main" / "proxy" / "mc_proxy.hpp").read_text(encoding="utf-8")
MC_PROXY = (ROOT / "main" / "proxy" / "mc_proxy.cpp").read_text(encoding="utf-8")
SLOT_READER = (ROOT / "main" / "protocol" / "slot_reader.cpp").read_text(encoding="utf-8")
ITEM_NAMES = (ROOT / "main" / "generated" / "item_names.inc").read_text(encoding="utf-8")
BLOCK_STATES = (ROOT / "main" / "generated" / "block_states.inc").read_text(encoding="utf-8")
BLOCK_MAP = (ROOT / "main" / "generated" / "block_map.js").read_text(encoding="utf-8")


def namespace_constants(namespace: str) -> dict[str, int]:
    match = re.search(
        rf"namespace {re.escape(namespace)} \{{(?P<body>.*?)\n\}} // namespace {re.escape(namespace)}",
        PROTOCOL_IDS,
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
        self.assertRegex(PROTOCOL_IDS, r"kProtocolVersion\s*=\s*774\s*;")
        self.assertRegex(PROTOCOL_IDS, r"kViewDistance\s*=\s*4\s*;")

    def test_protocol_and_proxy_are_acyclic(self) -> None:
        # protocol/ must never depend on proxy/ or CONFIG_MC_PROXY_ENABLE
        self.assertNotIn("proxy/", MC_CONNECTION_H)
        self.assertNotIn("proxy/", MC_CONNECTION)
        self.assertNotIn("CONFIG_MC_PROXY_ENABLE", MC_CONNECTION_H)
        self.assertNotIn("CONFIG_MC_PROXY_ENABLE", MC_CONNECTION)
        # proxy/ depends only on protocol primitives/abstractions, not MinecraftConnection
        self.assertNotIn("mc_connection.hpp", MC_PROXY_H)
        self.assertNotIn("mc_connection.hpp", MC_PROXY)

    def test_spawn_confirmation_uses_authoritative_ground_state(self) -> None:
        position_handler = MC_CONNECTION[
            MC_CONNECTION.index("if (pid == PacketId::PlayClientbound::PlayerPosition)") :
            MC_CONNECTION.index("if (pid == PacketId::PlayClientbound::Login)")
        ]
        self.assertIn("confirm.push_back(on_ground_ ? 0x01 : 0x00)", position_handler)

    def test_play_clientbound_ids(self) -> None:
        got = namespace_constants("PlayClientbound")
        expected_subset = {
            "BundleDelimiter": 0,
            "AddEntity": 1,
            "BlockEntityData": 6,
            "BlockUpdate": 8,
            "ChunkBatchFinished": 11,
            "ChunkBatchStart": 12,
            "ContainerSetContent": 18,
            "ContainerSetSlot": 20,
            "Disconnect": 32,
            "EntityPositionSync": 35,
            "ForgetLevelChunk": 37,
            "GameEvent": 38,
            "KeepAlive": 43,
            "LevelChunkWithLight": 44,
            "LightUpdate": 47,
            "Login": 48,
            "MoveEntityPos": 51,
            "MoveEntityPosRot": 52,
            "MoveEntityRot": 54,
            "Ping": 59,
            "PongResponse": 60,
            "PlayerPosition": 70,
            "RemoveEntities": 75,
            "Respawn": 80,
            "RotateHead": 81,
            "SectionBlocksUpdate": 82,
            "SetChunkCacheCenter": 92,
            "SetChunkCacheRadius": 93,
            "SetHeldSlot": 103,
            "SetPlayerInventory": 106,
            "SetTitleSubtitle": 110,
            "SetTitleText": 112,
            "StartConfiguration": 116,
            "TeleportEntity": 123,
            "Transfer": 127,
        }
        for name, value in expected_subset.items():
            self.assertEqual(got.get(name), value, f"mismatch for PlayClientbound::{name}")

    def test_play_serverbound_ids(self) -> None:
        got = namespace_constants("PlayServerbound")
        expected_subset = {
            "AcceptTeleportation": 0,
            "ChatCommand": 6,
            "ChatCommandSigned": 7,
            "ChatPacket": 8,
            "ChatSessionUpdate": 9,
            "ChunkBatchReceived": 10,
            "ClientTickEnd": 12,
            "ClientInformation": 13,
            "ConfigurationAcknowledged": 15,
            "CookieResponse": 20,
            "Interact": 25,
            "KeepAlive": 27,
            "MovePlayerPos": 29,
            "MovePlayerPosRot": 30,
            "MovePlayerRot": 31,
            "MovePlayerStatusOnly": 32,
            "PingRequest": 37,
            "PlayerAction": 40,
            "PlayerInput": 42,
            "PlayerLoaded": 43,
            "Pong": 44,
            "SetCarriedItem": 52,
            "Swing": 60,
            "UseItemOn": 63,
            "UseItem": 64,
        }
        for name, value in expected_subset.items():
            self.assertEqual(got.get(name), value, f"mismatch for PlayServerbound::{name}")

    def test_component_registry_was_rebased_to_104_entries(self) -> None:
        self.assertRegex(PROTOCOL_IDS, r"kRegistryCount\s*=\s*104\s*;")
        self.assertIn("adds > ComponentId::kRegistryCount", SLOT_READER)
        self.assertIn("removes > ComponentId::kRegistryCount", SLOT_READER)
        self.assertIn("case Profile:", SLOT_READER)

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
