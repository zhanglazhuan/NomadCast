"""Identity survives RSS paging and the Apple fallback; no network required."""
from pathlib import Path
import sys
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "server"))
import feedparser
from podcast_service import rss_parser, itunes_feed

guid = "CaseSensitive:publisher:" + "x" * 4096
xml = f'''<rss version="2.0"><channel><title>feed</title>
<item><guid isPermaLink="false">{guid}</guid><title>same title</title>
<enclosure url="https://cdn.example/a.m4a?one=1&amp;two=2" type="audio/mp4"/></item>
<item><guid isPermaLink="false">different</guid><title>same title</title>
<enclosure url="https://cdn.example/b.m4a" type="audio/mp4"/></item>
</channel></rss>'''.encode()
full = rss_parser._build_full_feed(xml, feedparser.parse(xml))
assert full["episodes"][0]["guid"] == guid
assert full["episodes"][1]["guid"] == "different"
assert full["episodes"][0]["audio_url"] == "https://cdn.example/a.m4a?one=1&two=2"
with patch.object(rss_parser, "_download_and_parse", return_value=full):
    first = rss_parser.parse_feed("https://feed.example/rss", offset=0, limit=1)
    second = rss_parser.parse_feed("https://feed.example/rss", offset=1, limit=1)
assert first["episodes"][0]["guid"] == guid
assert second["episodes"][0]["guid"] == "different"

response = Mock()
response.json.return_value = {"results": [
    {"wrapperType": "track", "collectionName": "feed", "trackCount": 2},
    {"wrapperType": "podcastEpisode", "episodeGuid": guid,
     "trackId": 18446744073709551615, "episodeUrl": "https://cdn.example/a.m4a"},
    {"wrapperType": "podcastEpisode", "trackId": 999,
     "episodeUrl": "https://cdn.example/b.m4a"},
]}
with patch.object(itunes_feed.requests, "get", return_value=response):
    apple = itunes_feed._load_full(123456789, 1)
assert apple["episodes"][0]["guid"] == guid
assert apple["episodes"][0]["track_id"] == "18446744073709551615"
assert apple["episodes"][1]["guid"] == ""  # no synthetic GUID that differs from RSS
print("Server identity passed: opaque full GUID, paging, enclosure, Apple fallback")
