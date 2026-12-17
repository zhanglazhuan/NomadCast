"""电台流转发

统一走服务器代理。MP3/AAC 直接字节透传；HLS 解析 m3u8 并把分片 URL 改写为
`?uuid=..&seg=N` 形式的相对引用。设备按 HLS/RFC 3986 规范相对「播放列表 URL」
解析分片地址，因此天然适配 /podcast 前缀等反向代理挂载，无需在服务端拼绝对 URL。

直播 HLS（无 ENDLIST）的关键：分片必须按 **绝对媒体序号** 编号（`seg=<media_seq+i>`），
而不是每次从 0 开始。否则设备端 http_stream 的 playlist 去重逻辑会把「新快照」里
改写后仍是 `seg=0..N` 的分片当作已播放过的旧分片，永远拉不到新分片 → 进入
「Fetching again」死循环（每隔几十 ms 重拉一次列表、永远读不到音频），表现为
播放中途卡死。
"""
import re
import threading
import time
from collections import deque
from urllib.parse import urljoin

import requests

USER_AGENT = "NomadCast/0.2 (radio proxy; +https://nomadcast.omagine.net)"
CHUNK_SIZE = 65536
_PLAYLIST_TTL = 3.0   # 秒 — 直播 m3u8 一般几秒刷新一次；过小会赶不上分片拉取

_playlist_cache: dict[str, tuple[float, str, list[str], int]] = {}  # uuid -> (ts, raw, segs, media_seq)
_playlist_lock = threading.Lock()
# 每个 uuid 保留最近若干快照的 (media_seq, segs)，供 segment() 在播放列表滚过之后
# 仍能解析设备刚请求的分片（覆盖分片播放时长，避免窗口滑动竞态）。
_seg_history: dict[str, deque[tuple[int, list[str]]]] = {}
_HISTORY_LEN = 8

_MEDIA_SEQ_RE = re.compile(r"^#EXT-X-MEDIA-SEQUENCE:\s*(\d+)", re.MULTILINE)


def is_hls(station: dict) -> bool:
    return bool(station.get("hls")) or ".m3u8" in (station.get("url") or "")


def _fetch_playlist(uuid: str, stream_url: str) -> tuple[str, list[str], int]:
    """拉取并缓存 m3u8，返回 (raw_text, 分片绝对 URL 列表, media_sequence)。"""
    now = time.time()
    with _playlist_lock:
        entry = _playlist_cache.get(uuid)
        if entry and now - entry[0] < _PLAYLIST_TTL:
            return entry[1], entry[2], entry[3]

    resp = requests.get(stream_url, headers={"User-Agent": USER_AGENT}, timeout=30)
    resp.raise_for_status()
    raw = resp.text
    segs = [urljoin(stream_url, ln.strip())
            for ln in raw.splitlines()
            if ln.strip() and not ln.strip().startswith("#")]
    m = _MEDIA_SEQ_RE.search(raw)
    media_seq = int(m.group(1)) if m else 0

    with _playlist_lock:
        _playlist_cache[uuid] = (now, raw, segs, media_seq)
        hist = _seg_history.setdefault(uuid, deque())
        # 同一快照（media_seq 未变）不重复入队，只更新内容。
        if hist and hist[-1][0] == media_seq:
            hist[-1] = (media_seq, segs)
        else:
            hist.append((media_seq, segs))
            while len(hist) > _HISTORY_LEN:
                hist.popleft()
    return raw, segs, media_seq


def hls_playlist(uuid: str, stream_url: str) -> str:
    """返回改写后的 m3u8：分片行替换为按绝对媒体序号编号的 `?uuid=..&seg=N`。

    绝对编号（`seg=<media_seq+i>`）保证每次直播快照滚动后分片 URL 都不同，
    设备端才能识别「新」分片并继续播放，而不是死循环重拉旧列表。
    """
    raw, _segs, media_seq = _fetch_playlist(uuid, stream_url)
    out: list[str] = []
    idx = 0
    for ln in raw.splitlines():
        s = ln.strip()
        if s and not s.startswith("#"):
            out.append(f"?uuid={uuid}&seg={media_seq + idx}")
            idx += 1
        else:
            out.append(ln)
    return "\n".join(out)


def passthrough(stream_url: str):
    """返回 (status, content_type, generator)，用于 MP3/AAC 字节透传。

    `Icy-MetaData: 0` 让 icecast/shoutcast 源关闭内联元数据，避免字节流里
    混入电台曲目元数据干扰解码。
    """
    headers = {"User-Agent": USER_AGENT, "Icy-MetaData": "0"}
    resp = requests.get(stream_url, headers=headers, stream=True,
                        timeout=30, allow_redirects=True)
    resp.raise_for_status()
    content_type = resp.headers.get("Content-Type", "audio/mpeg")

    def generate():
        try:
            for chunk in resp.iter_content(chunk_size=CHUNK_SIZE):
                if chunk:
                    yield chunk
        finally:
            resp.close()

    return resp.status_code, content_type, generate()


def segment(uuid: str, stream_url: str, i: int) -> tuple[bytes | None, str | None]:
    """返回绝对媒体序号 i 对应分片的 (bytes, content_type)；越界返回 (None, None)。"""
    # 先查历史快照：直播窗口滑动后，设备可能仍在请求上一个快照里的分片。
    with _playlist_lock:
        hist = _seg_history.get(uuid)
        if hist:
            for media_seq, segs in reversed(hist):
                pos = i - media_seq
                if 0 <= pos < len(segs):
                    seg_url = segs[pos]
                    break
            else:
                return None, None
        else:
            return None, None
    resp = requests.get(seg_url, headers={"User-Agent": USER_AGENT}, timeout=30)
    resp.raise_for_status()
    return resp.content, resp.headers.get("Content-Type", "video/mp2t")
