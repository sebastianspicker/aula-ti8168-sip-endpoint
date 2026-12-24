"""Shared paths and stand-ins for the live campaign tests; nothing contacts a device."""
import contextlib
import sys
import types
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
for _name in ("live", "console"):
    sys.path.insert(0, str(ROOT / "tooling" / _name))

LIMITS = {
    "minimum_available_ram_mib": 64, "managed_rss_mib": 128, "managed_rss_growth_mib": 8,
    "managed_fd_count": 256, "managed_fd_growth": 8, "managed_cpu_percent": 90,
    "managed_cpu_consecutive_samples": 5, "campaign_state_growth_mib": 8, "warmup_minutes": 10,
}


def session(**overrides):
    values = {
        "session_id": "lab1", "limits": LIMITS, "target_ipv4": "192.0.2.2", "host_ipv4": "192.0.2.1",
        "ssh_port": 22, "ssh_user": "root", "peer_sip_port": 5060, "version_a": "a", "version_b": "b",
    }
    values.update(overrides)
    return types.SimpleNamespace(**values)


def master(*_arguments):
    return contextlib.nullcontext((Path("known"), Path("control")))


def private_work(directory):
    """Give campaign_evidence a throwaway repository root."""
    (Path(directory) / ".work").mkdir(mode=0o700)
    return Path(directory)
