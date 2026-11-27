"""Static regression checks for Mineflayer-style rank/title tracking."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
PROTOCOL_IDS = (ROOT / "main" / "protocol" / "protocol_ids.hpp").read_text(encoding="utf-8")
CONNECTION = (ROOT / "main" / "protocol" / "mc_connection.cpp").read_text(encoding="utf-8")
CONNECTION_H = (ROOT / "main" / "protocol" / "mc_connection.hpp").read_text(encoding="utf-8")
TEXT = (ROOT / "main" / "protocol" / "text_component.cpp").read_text(encoding="utf-8")
CONTROL = (ROOT / "main" / "app" / "bot_control.cpp").read_text(encoding="utf-8")
HTTP = (ROOT / "main" / "web" / "http_server.cpp").read_text(encoding="utf-8")
PAGE = (ROOT / "main" / "web" / "index.html").read_text(encoding="utf-8")


class RankDisplayTest(unittest.TestCase):
    def test_tracks_protocol_774_title_and_subtitle(self) -> None:
        self.assertRegex(PROTOCOL_IDS, r"SetTitleSubtitle\s*=\s*110\s*;")
        self.assertRegex(PROTOCOL_IDS, r"SetTitleText\s*=\s*112\s*;")
        self.assertIn("ParseTextComponent(pkt, off, &text)", CONNECTION)
        self.assertIn("latest_subtitle_ = text", CONNECTION)
        self.assertIn("latest_title_ = text", CONNECTION)

    def test_rank_prefers_subtitle_like_reference_bot(self) -> None:
        self.assertIn("std::string   GetRankText() const", CONNECTION_H)
        self.assertIn(
            "return latest_subtitle_.empty() ? latest_title_ : latest_subtitle_;",
            CONNECTION,
        )
        self.assertIn("status.rank = conn->GetRankText()", CONTROL)

    def test_network_nbt_text_is_bounded(self) -> None:
        self.assertIn("constexpr std::size_t kMaxTextBytes = 160", TEXT)
        self.assertIn('name == "text" || name == "extra"', TEXT)
        self.assertIn('name == "with"', TEXT)

    def test_status_api_and_page_expose_rank(self) -> None:
        self.assertIn('\\"rank\\":\\"%s\\"', HTTP)
        self.assertIn('id="rank"', PAGE)
        self.assertIn("$('rank').textContent=s.rank||'–'", PAGE)


if __name__ == "__main__":
    unittest.main()
