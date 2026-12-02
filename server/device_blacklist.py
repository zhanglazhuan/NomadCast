"""Device-ID blacklist — stores device IDs whose requests are rejected.

Each device identifies itself via the `X-Device-Id` header (12 uppercase hex
chars derived from its WiFi STA MAC). When an ID is listed here, the Flask
`before_request` hook in server.py returns 403 for every /api/ request carrying
that ID, before the route runs — so a blacklisted device can neither fetch data
nor manage the blacklist itself.

Storage is a plain JSON file (device_blacklist.json) on disk, matching the
file-based storage used by accounts.json / blacklist.json. IDs are normalized
to uppercase and de-duplicated.
"""

import json
import threading
from pathlib import Path

DEVICE_BLACKLIST_FILE = Path(__file__).parent / "device_blacklist.json"

# Load → modify → save is a read-modify-write cycle; guard it so concurrent
# add/remove calls can't clobber each other (same pattern as accounts.py).
_LOCK = threading.Lock()


def _load() -> list:
    if not DEVICE_BLACKLIST_FILE.exists():
        return []
    try:
        with open(DEVICE_BLACKLIST_FILE, "r", encoding="utf-8") as f:
            data = json.load(f)
    except (json.JSONDecodeError, OSError):
        return []
    if not isinstance(data, list):
        return []
    return [str(x).strip().upper() for x in data if isinstance(x, str) and str(x).strip()]


def _save(ids):
    with open(DEVICE_BLACKLIST_FILE, "w", encoding="utf-8") as f:
        json.dump(sorted(set(ids)), f, indent=2)


def is_device_blacklisted(device_id: str) -> bool:
    """True if the given device ID is on the blacklist."""
    if not device_id:
        return False
    return device_id.strip().upper() in set(_load())


def add(device_id: str):
    did = device_id.strip().upper()
    if not did:
        return
    with _LOCK:
        ids = _load()
        if did not in ids:
            ids.append(did)
            _save(ids)


def remove(device_id: str):
    did = device_id.strip().upper()
    if not did:
        return
    with _LOCK:
        ids = [x for x in _load() if x != did]
        _save(ids)


def all_ids() -> list:
    return sorted(set(_load()))
