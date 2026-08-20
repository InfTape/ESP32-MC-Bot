"""Static checks for dual-account isolation and credential handling."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
CONTROL_H = (ROOT / "main" / "bot_control.hpp").read_text(encoding="utf-8")
CONTROL = (ROOT / "main" / "bot_control.cpp").read_text(encoding="utf-8")
ACCOUNTS = (ROOT / "main" / "account_manager.cpp").read_text(encoding="utf-8")
HTTP = (ROOT / "main" / "http_server.cpp").read_text(encoding="utf-8")
PROTOCOL = (ROOT / "main" / "mc_protocol.cpp").read_text(encoding="utf-8")


class DualAccountTest(unittest.TestCase):
    def test_two_isolated_connections_and_movement_queues(self) -> None:
        self.assertIn("kMaxAccounts = 2", CONTROL_H)
        self.assertIn("s_conn[kMaxAccounts]", CONTROL)
        self.assertIn("s_action_queue[kMaxAccounts]", CONTROL)
        self.assertIn('{"mc_move0", "mc_move1"}', CONTROL)

    def test_credentials_are_runtime_per_session(self) -> None:
        self.assertIn('nvs_open("mc_accounts"', ACCOUNTS)
        self.assertIn("auth_password_ = auth_password", PROTOCOL)
        self.assertNotIn("CONFIG_MC_AUTHME_PASSWORD).length()", PROTOCOL)
        self.assertIn('verb == "login" || verb == "register"', PROTOCOL)
        self.assertIn("[play] sent ChatCommand: /%s [redacted]", PROTOCOL)

    def test_management_api_never_returns_password(self) -> None:
        self.assertIn('{ .uri = "/accounts"', HTTP)
        self.assertIn('{ .uri = "/account/connect"', HTTP)
        self.assertIn('{ .uri = "/account/disconnect"', HTTP)
        accounts_handler = HTTP[
            HTTP.index("static esp_err_t accounts_get"):
            HTTP.index("static esp_err_t account_update_post")
        ]
        self.assertIn("password_set", accounts_handler)
        self.assertNotIn("password\\\":\\\"", accounts_handler)


if __name__ == "__main__":
    unittest.main()
