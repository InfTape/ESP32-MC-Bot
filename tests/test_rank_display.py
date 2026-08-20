"""Static regression checks for Mineflayer-style rank/title tracking."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
PROTOCOL = (ROOT / "main" / "mc_protocol.cpp").read_text(encoding="utf-8")
HEADER = (ROOT / "main" / "mc_protocol.hpp").read_text(encoding="utf-8")
TEXT = (ROOT / "main" / "text_component.cpp").read_text(encoding="utf-8")
CONTROL = (ROOT / "main" / "bot_control.cpp").read_text(encoding="utf-8")
HTTP = (ROOT / "main" / "http_server.cpp").read_text(encoding="utf-8")
PAGE = (ROOT / "main" / "index.html").read_text(encoding="utf-8")


class RankDisplayTest(unittest.TestCase):
    def test_tracks_protocol_774_title_and_subtitle(self) -> None:
        self.assertIn("SetTitleSubtitle  = 110", PROTOCOL)
        self.assertIn("SetTitleText      = 112", PROTOCOL)
        self.assertIn("ParseTextComponent(pkt, off, &text)", PROTOCOL)
        self.assertIn("latest_subtitle_ = text", PROTOCOL)
        self.assertIn("latest_title_ = text", PROTOCOL)

    def test_rank_prefers_subtitle_like_reference_bot(self) -> None:
        self.assertIn("std::string   GetRankText() const", HEADER)
        self.assertIn(
            "return latest_subtitle_.empty() ? latest_title_ : latest_subtitle_;",
            PROTOCOL,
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
