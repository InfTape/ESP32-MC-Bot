"""Static regression checks for the protocol-774 takeover proxy."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
PROXY = (ROOT / "main" / "takeover_proxy.cpp").read_text(encoding="utf-8")
PROTOCOL = (ROOT / "main" / "mc_protocol.cpp").read_text(encoding="utf-8")
ACCOUNTS = (ROOT / "main" / "account_manager.cpp").read_text(encoding="utf-8")
HTTP = (ROOT / "main" / "http_server.cpp").read_text(encoding="utf-8")
PAGE = (ROOT / "main" / "index.html").read_text(encoding="utf-8")
KCONFIG = (ROOT / "main" / "Kconfig.projbuild").read_text(encoding="utf-8")
SDK_DEFAULTS = (ROOT / "sdkconfig.defaults").read_text(encoding="utf-8")


class TakeoverProxyTest(unittest.TestCase):
    def test_proxy_is_protocol_774_and_single_client(self) -> None:
        self.assertIn("protocol != mc::kProtocolVersion", PROXY)
        self.assertIn('"protocol\\":774', PROXY)
        server = PROXY[PROXY.index("void ServerTask") : PROXY.index("} // namespace")]
        self.assertLess(server.index("BeginSession(client, address)"),
                        server.index("HandleConnection(client, address)"))

    def test_every_downstream_phase_is_tracked_and_bounded(self) -> None:
        for stage in (
            "Handshake", "Status", "LoginStart", "LoginAcknowledged",
            "Configuration", "Replay", "Play", "Closing",
        ):
            self.assertIn(f"SessionStage::{stage}", PROXY)
        self.assertIn("SO_RCVTIMEO", PROXY)
        self.assertIn("kHandshakeTimeoutMs = 1000", PROXY)
        self.assertIn("kStatusPingTimeoutMs", PROXY)
        self.assertIn("kLoginTimeoutMs", PROXY)
        self.assertIn("kConfigurationTimeoutMs", PROXY)
        self.assertIn("kPlayTimeoutMs", PROXY)

    def test_only_first_account_is_takeover_upstream(self) -> None:
        self.assertIn("if (account != 0 || connection == nullptr) return;", PROXY)
        self.assertIn("takeover_proxy::UpstreamRegistration", ACCOUNTS)

    def test_replay_cache_is_bounded(self) -> None:
        self.assertIn("CONFIG_MC_TAKEOVER_CACHE_BYTES", PROXY)
        self.assertIn("CONFIG_MC_TAKEOVER_MAX_CHUNKS", PROXY)
        self.assertIn("EvictLeastUsefulChunkLocked", PROXY)
        self.assertIn("ChunkDistanceLocked", PROXY)
        self.assertIn("kBootstrapLimit", PROXY)
        self.assertIn("range 524288 5242880", KCONFIG)
        self.assertIn("range 1 81", KCONFIG)

    def test_view_distance_four_matches_nine_by_nine_cache(self) -> None:
        identity = PROTOCOL[
            PROTOCOL.index("void MinecraftConnection::SendConfigurationIdentity()") :
            PROTOCOL.index("void MinecraftConnection::SendChatCommand")
        ]
        self.assertIn("info.push_back(4)", identity)
        self.assertRegex(
            KCONFIG,
            r"config MC_TAKEOVER_MAX_CHUNKS\s+"
            r'int "最多缓存区块数"\s+default 81',
        )
        self.assertIn("CONFIG_MC_TAKEOVER_MAX_CHUNKS=81", SDK_DEFAULTS)
        self.assertIn("kDownstreamViewDistance = 4", PROXY)

    def test_chunk_replay_uses_latest_center_and_teleports_last(self) -> None:
        self.assertIn("kPlayClientboundUnloadChunk = 37", PROXY)
        self.assertIn("kPlayClientboundSetChunkCacheCenter = 92", PROXY)
        self.assertIn("kPlayClientboundSetChunkCacheRadius = 93", PROXY)
        self.assertIn("RemoveChunkLocked", PROXY)
        replay = PROXY[
            PROXY.index("bool ReplayPlay") :
            PROXY.index("bool FilterAutomaticServerbound")
        ]
        self.assertIn("AcquireTakeoverControl(&takeover_pose)", replay)
        self.assertIn("kLocalTakeoverTeleportId", replay)
        self.assertIn("takeover_pose.x", replay)
        self.assertNotIn("position = s_latest_position", replay)
        self.assertLess(replay.index("latest_packet_ids.size()"),
                        replay.index("kPlayClientboundChunkBatchStart"))
        self.assertIn(
            "packet_id == kPlayClientboundSetChunkCacheRadius",
            replay,
        )
        synthesized_radius = replay.index(
            "mc::AppendVarInt(downstream_view_distance,"
        )
        self.assertLess(
            synthesized_radius,
            replay.index("kPlayClientboundChunkBatchStart"),
        )
        self.assertGreater(replay.rindex("kPlayClientboundPosition"),
                           replay.index("kPlayClientboundChunkBatchFinished"))

    def test_player_list_and_entities_are_cached_and_replayed(self) -> None:
        for constant in (
            "kPlayClientboundAddEntity = 1",
            "kPlayClientboundEntityPositionSync = 35",
            "kPlayClientboundPlayerRemove = 67",
            "kPlayClientboundPlayerInfo = 68",
            "kPlayClientboundRemoveEntities = 75",
            "kPlayClientboundEntityMetadata = 97",
            "kPlayClientboundEntityEquipment = 100",
            "kPlayClientboundTeleportEntity = 123",
            "kPlayerEntityType = 155",
        ):
            self.assertIn(constant, PROXY)
        self.assertIn("kMaxCachedPlayerEntities = 128", PROXY)
        self.assertIn("kMaxCachedPlayerProfiles = 128", PROXY)
        self.assertIn("kMaxEntityStateFrames = 64", PROXY)
        self.assertIn("ReserveEssentialLocked(frame.size())", PROXY)
        self.assertIn("StorePlayerProfileLocked(uuid, frame)", PROXY)

        store = PROXY[
            PROXY.index("void StorePlayLocked") :
            PROXY.index("bool SendAll")
        ]
        self.assertLess(store.index("StorePlayerListLocked"),
                        store.index("kPlayClientboundChunk"))
        self.assertLess(store.index("StorePlayerEntityLocked"),
                        store.index("kPlayClientboundChunk"))

        replay = PROXY[
            PROXY.index("bool ReplayPlay") :
            PROXY.index("bool FilterAutomaticServerbound")
        ]
        self.assertLess(replay.index("s_player_list_lifecycle_frames"),
                        replay.index("kPlayClientboundChunkBatchStart"))
        self.assertGreater(replay.index("entity.spawn"),
                           replay.index("kPlayClientboundChunkBatchFinished"))
        self.assertLess(replay.index("entity.spawn"),
                        replay.rindex("kPlayClientboundPosition"))
        self.assertLess(replay.index("entity.player_info"),
                        replay.index("entity.spawn"))
        self.assertIn("kPlayClientboundEntityPositionSync, sync", replay)

    def test_backend_switch_discards_stale_replay_state(self) -> None:
        self.assertIn("kPlayClientboundStartConfiguration = 116", PROXY)
        start_config = PROXY[
            PROXY.index("if (packet_id == kPlayClientboundStartConfiguration)") :
            PROXY.index("if (packet_id == kPlayClientboundLogin)")
        ]
        self.assertIn("shutdown(s_client_fd, SHUT_RDWR)", start_config)
        self.assertIn("ClearAllCachesLocked()", start_config)

    def test_bot_and_client_do_not_duplicate_automatic_packets(self) -> None:
        self.assertIn("FilterAutomaticServerbound", PROXY)
        for packet in ("kPlayServerboundChunkBatchAck",
                       "kPlayServerboundPlayerLoaded"):
            self.assertIn(packet, PROXY)
        automatic_filter = PROXY[
            PROXY.index("bool FilterAutomaticServerbound") :
            PROXY.index("bool IsClientAutomaticReply")
        ]
        self.assertNotIn("kPlayServerboundKeepAlive", automatic_filter)
        self.assertNotIn("kPlayServerboundPong", automatic_filter)
        self.assertIn("bool ForwardAutomaticClientbound", PROXY)
        self.assertIn("ForwardAutomaticClientbound(", PROTOCOL)
        clientbound_router = PROXY[
            PROXY.index("bool ForwardAutomaticClientbound") :
            PROXY.index("bool ClientConfirmsTeleport")
        ]
        self.assertIn("kPlayClientboundKeepAlive", clientbound_router)
        self.assertIn("kPlayClientboundPing", clientbound_router)
        self.assertIn("EnqueueClientboundFrame", clientbound_router)
        self.assertIn("takeover_control_active_.load", PROTOCOL)
        self.assertIn("ClientConfirmsTeleport(this)", PROTOCOL)
        self.assertNotIn(
            "packet_id == kPlayServerboundAcceptTeleport ||",
            PROXY[PROXY.index("bool FilterAutomaticServerbound") :
                  PROXY.index("void ReleaseClient")],
        )

    def test_only_local_teleport_confirmation_is_consumed(self) -> None:
        play = PROXY[
            PROXY.index("SetStage(fd, SessionStage::Play)") :
            PROXY.index("void ConfigureClientSocket")
        ]
        self.assertIn("teleport_id == kLocalTakeoverTeleportId", play)
        self.assertIn("ForwardTakeoverPacket(packet_id, payload)", play)

    def test_takeover_waits_until_the_client_loaded_the_world(self) -> None:
        play = PROXY[
            PROXY.index("SetStage(fd, SessionStage::Play)") :
            PROXY.index("void ConfigureClientSocket")
        ]
        self.assertIn("bool movement_armed = false", play)
        self.assertIn(
            "packet_id == kPlayServerboundPlayerLoaded",
            play,
        )
        self.assertIn("movement armed after client world load", play)
        self.assertIn(
            "packet_id != kPlayServerboundAcceptTeleport",
            play,
        )
        self.assertLess(
            play.index("movement_armed = true"),
            play.index("ForwardTakeoverPacket(packet_id, payload)"),
        )
        self.assertIn("discard_post_load_movement = true", play)
        self.assertIn("IsMovementPacket(packet_id)", play)
        self.assertLess(
            play.index("IsMovementPacket(packet_id)"),
            play.index("ForwardTakeoverPacket(packet_id, payload)"),
        )

    def test_automatic_replies_bypass_world_load_movement_gate(self) -> None:
        play = PROXY[
            PROXY.index("SetStage(fd, SessionStage::Play)") :
            PROXY.index("void ConfigureClientSocket")
        ]
        automatic = play.index(
            "const bool automatic_reply = IsClientAutomaticReply(packet_id)"
        )
        movement_gate = play.index(
            "if (!automatic_reply && !movement_armed"
        )
        filtered = play.index(
            "if (!automatic_reply && FilterAutomaticServerbound(packet_id))"
        )
        self.assertLess(automatic, movement_gate)
        self.assertLess(movement_gate, filtered)

    def test_live_world_frames_use_a_bounded_sender_queue(self) -> None:
        upstream = PROXY[
            PROXY.index("void OnUpstreamFrame") :
            PROXY.index("bool ClientConfirmsTeleport")
        ]
        self.assertIn("EnqueueClientboundFrame", upstream)
        self.assertNotIn("SendRawFrame(", upstream)
        self.assertIn(
            "packet_id != kPlayClientboundSetChunkCacheRadius",
            upstream,
        )
        self.assertIn("kOutboundQueueDepth = 512", PROXY)
        self.assertIn(
            "kOutboundQueueByteLimit = 4 * 1024 * 1024",
            PROXY,
        )
        self.assertIn("kOutboundQueueWaitMs = 256", PROXY)
        self.assertIn("ClientboundSenderTask", PROXY)
        self.assertIn('"mc_takeover_tx"', PROXY)

    def test_player_position_requires_the_exact_774_layout(self) -> None:
        position = PROTOCOL[
            PROTOCOL.index(
                "if (pid == PacketId::PlayClientbound::PlayerPosition)"
            ) :
            PROTOCOL.index("if (pid == PacketId::PlayClientbound::Login)")
        ]
        self.assertIn("pkt.size() - off != 60", position)
        self.assertIn("malformed PlayerPosition payload", position)

    def test_disconnect_restores_bot_control(self) -> None:
        release = PROXY[
            PROXY.index("void ReleaseClient") : PROXY.index("bool HandleLogin")
        ]
        self.assertIn("s_controlled_connection.store(nullptr", release)
        self.assertIn("ReleaseTakeoverControl()", release)
        protocol_release = PROTOCOL[
            PROTOCOL.index("void MinecraftConnection::ReleaseTakeoverControl") :
            PROTOCOL.index("void MinecraftConnection::ForwardTakeoverPacket")
        ]
        self.assertNotIn("PlayServerbound::ClientTickEnd", protocol_release)

    def test_web_status_and_disconnect_controls_are_exposed(self) -> None:
        self.assertIn('{ .uri = "/takeover"', HTTP)
        self.assertIn('{ .uri = "/takeover/disconnect"', HTTP)
        for field in (
            "session_connected", "stage", "peer",
            "last_error_stage", "last_error", "has_view_center",
            "view_center", "view_distance", "player_list_frames",
            "player_entities",
        ):
            self.assertIn(f'\\"{field}\\"', HTTP)
        self.assertIn('id="takeStage"', PAGE)
        self.assertIn('id="takeError"', PAGE)
        self.assertIn("pollTakeover()", PAGE)
        self.assertIn("takeoverDisconnect()", PAGE)
        self.assertIn("CONFIG_LWIP_MAX_SOCKETS=16", SDK_DEFAULTS)


if __name__ == "__main__":
    unittest.main()
