"""
P1-4 Safe Live Pro Tools Test Harness (for opendof-bridge Phase 2.0).

Guarantees:
  - Temp directory creation is inside try/finally from step 0.
  - Verifies EuControl & MC_Client are stopped and Pro Tools starts with PT_NoOpenedSession.
  - Verifies exact open session path before save_on_close=False.
  - Confirms PT_NoOpenedSession BEFORE removing ONLY this run's temp directory;
    preserves temp dir and raises loudly if close/confirmation fails.
  - Never touches MCP_Test_Lab.ptx, protools-mcp, global Loop mode, or global I/O.
"""

from __future__ import annotations

import hashlib
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import wave
from contextlib import contextmanager
from pathlib import Path
from typing import Dict, Iterator, List, Tuple

_REPO_ROOT = Path(__file__).resolve().parents[2]
PROTOOLS_MCP_DIR = Path(os.environ.get("PROTOOLS_MCP_DIR", str(_REPO_ROOT.parent / "protools-mcp")))
sys.path.insert(0, str(PROTOOLS_MCP_DIR / "src"))
from protools_mcp.ptsl_client import PTSLClient  # noqa: E402

MCP_TEST_LAB_PTX = PROTOOLS_MCP_DIR / "test_session" / "MCP_Test_Lab" / "MCP_Test_Lab.ptx"


def snapshot_audio_procs() -> List[str]:
    out = subprocess.check_output(["ps", "-axo", "pid,comm"], text=True)
    return sorted(
        ln.strip()
        for ln in out.splitlines()
        if any(k in ln for k in ("Pro Tools", "EuControl", "MC_Client", "dns-sd", "opendof-bridge"))
        and "Crashpad" not in ln
        and "QtWebEngine" not in ln
    )


def assert_eucon_daemons_stopped() -> None:
    procs = snapshot_audio_procs()
    bad = [p for p in procs if "EuControl" in p or "MC_Client" in p]
    if bad:
        raise RuntimeError(f"Refusing live test while EuControl/MC_Client running: {bad}")


def assert_no_open_session(retries: int = 10, delay: float = 0.5) -> None:
    for i in range(retries):
        try:
            with PTSLClient("OpenDOFSafe", "OpenDOFSafe") as pt:
                try:
                    si = pt.get_session_info()
                    raise RuntimeError(f"Session unexpectedly still open: {si}")
                except Exception as exc:
                    if "NoOpenedSession" in str(exc):
                        return
                    raise
        except RuntimeError:
            raise
        except Exception:
            if i == retries - 1:
                raise
            time.sleep(delay)


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def protools_mcp_git_clean() -> bool:
    out = subprocess.check_output(
        ["git", "-C", str(PROTOOLS_MCP_DIR), "status", "--porcelain"], text=True
    ).strip()
    return out == ""


def generate_sine_wav(path: Path, *, duration_sec: float = 20.0, freq_hz: float = 1000.0,
                      dbfs: float = -18.0, sample_rate: int = 48000) -> Path:
    amp = 10.0 ** (dbfs / 20.0)
    n_samples = int(duration_sec * sample_rate)
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)  # 16-bit PCM
        wf.setframerate(sample_rate)
        frames = bytearray()
        for i in range(n_samples):
            val = int(round(32767.0 * amp * math.sin(2.0 * math.pi * freq_hz * i / sample_rate)))
            frames += struct.pack("<h", max(-32768, min(32767, val)))
        wf.writeframes(bytes(frames))
    return path


@contextmanager
def isolated_temp_session(
    prefix: str = "opendof_m1_",
    session_name: str = "OpenDOF_M1_Temp",
    with_tone_track: bool = True,
) -> Iterator[Dict[str, object]]:
    """
    Create a brand-new blank Pro Tools session inside a temp directory, optionally importing
    a generated -18 dBFS 1 kHz sine track, and guarantee P1-4 safe close & cleanup on exit.
    """
    assert_eucon_daemons_stopped()
    assert_no_open_session()
    sha_before = sha256_file(MCP_TEST_LAB_PTX) if MCP_TEST_LAB_PTX.exists() else ""
    if not protools_mcp_git_clean():
        raise RuntimeError("protools-mcp git working tree is not clean before run")

    temp_root: Path | None = None
    ptx_path: Path | None = None
    playing_started = False

    try:
        temp_root = Path(tempfile.mkdtemp(prefix=prefix))
        with PTSLClient("OpenDOFM1", "OpenDOFM1") as pt:
            pt.create_session(session_name, str(temp_root), io_settings="Last Used")
            time.sleep(0.8)
            ptx_path = Path(pt.get_session_info().get("session_path", "")).resolve()
            if temp_root.resolve() not in ptx_path.parents:
                raise RuntimeError(f"Created session path {ptx_path} outside temp root {temp_root}")

            if with_tone_track:
                wav_path = generate_sine_wav(temp_root / "M1_Tone.wav", duration_sec=25.0, dbfs=-18.0)
                pt.import_audio_files(
                    [str(wav_path)],
                    location="ML_SessionStart",
                    destination="MD_NewTrack",
                    audio_operations="AOperations_CopyAudio",
                )
                time.sleep(0.8)

        ctx = {
            "temp_root": temp_root,
            "ptx_path": ptx_path,
            "set_playing": lambda flag: None,
        }

        def _mark_playing(flag: bool) -> None:
            nonlocal playing_started
            playing_started = flag

        ctx["set_playing"] = _mark_playing
        yield ctx
    finally:
        cleanup_err: Exception | None = None
        try:
            if playing_started:
                try:
                    with PTSLClient("OpenDOFStop", "OpenDOFStop") as pt:
                        st = pt.call("CId_GetTransportState", {})
                        if isinstance(st, dict) and st.get("current_setting") == "TState_TransportPlaying":
                            pt.toggle_play()
                            time.sleep(0.4)
                except Exception:
                    pass

            if ptx_path is not None:
                with PTSLClient("OpenDOFClose", "OpenDOFClose") as pt:
                    cur_raw = pt.get_session_info().get("session_path", "")
                    cur = Path(cur_raw).resolve()
                    if cur != ptx_path.resolve():
                        raise RuntimeError(
                            f"Refusing to close unexpected session {cur} != {ptx_path.resolve()}"
                        )
                    pt.close_session(save_on_close=False)
                time.sleep(1.0)
                assert_no_open_session(retries=12, delay=0.5)
        except Exception as exc:
            cleanup_err = exc

        # ONLY delete temp_root if Pro Tools confirmed PT_NoOpenedSession!
        if cleanup_err is None and temp_root is not None and temp_root.exists():
            shutil.rmtree(temp_root)
        elif cleanup_err is not None:
            raise RuntimeError(
                f"Safe cleanup halted (temp dir preserved at {temp_root}): {cleanup_err}"
            ) from cleanup_err

        # Final red-line integrity verification
        if sha_before and MCP_TEST_LAB_PTX.exists():
            sha_after = sha256_file(MCP_TEST_LAB_PTX)
            if sha_after != sha_before:
                raise RuntimeError("RED LINE VIOLATION: MCP_Test_Lab.ptx SHA-256 changed!")
        if not protools_mcp_git_clean():
            raise RuntimeError("RED LINE VIOLATION: protools-mcp git status became dirty!")
        assert_eucon_daemons_stopped()
