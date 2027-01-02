#!/bin/bash
# Copyright (C) 2026 Francesco Nano
#
# This file is part of the Open Live Mixing System (OLMS).
#
# OLMS is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# Created with AI collaboration. Visit: https://openlivemixingsystem.org/

# Sanitized, offline-first diagnostic bundle builder (olms bug-report).
# Never transmits telemetry automatically; strictly excludes audio, media,
# Wi-Fi PSKs, passwords/PINs/tokens, and TLS private keys.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -f "${SCRIPT_DIR}/../lib/olms/common.sh" ]]; then
    # shellcheck source=../lib/olms/common.sh
    source "${SCRIPT_DIR}/../lib/olms/common.sh"
else
    # shellcheck source=/usr/lib/olms/common.sh
    source /usr/lib/olms/common.sh
fi

exec python3 - "${OLMS_VERSION}" "${OLMS_ETC_DIR}" "${OLMS_RUN_DIR}" "${OLMS_REPORTS_DIR}" "${OLMS_LIB_DIR}" "${OLMS_TOOLS_DIR}" "$@" <<'EOF_PY'
import argparse
import datetime
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request

MAX_BUNDLES = 5
MAX_CRASHES = 10
MAX_TOTAL_REPORTS_BYTES = 50 * 1024 * 1024  # 50 MB hard cap
VALID_CATEGORIES = ("audio", "plugin", "ui", "network", "hardware", "other")

OLMS_UNITS = [
    "olms-engine.service",
    "olms-control-hub.service",
    "olms-health-guard.service",
    "olms-jack@alsa.service",
    "olms-jack@dummy.service",
    "olms-jack@aloop.service",
    "olms-aoip-bridge.service",
    "olms-aoip-mirror.service",
    "olms-dsp-node.service",
    "olms-plugin-rack.service",
    "olms-media-gateway.service",
    "olms-player.service",
    "olms-webui.service",
    "olms-controllers.service",
    "olms-rt-tuning.service",
    "olms-irq-pinning.service",
    "olms-audio-prep.service",
]

RUNTIME_JSON_FILES = [
    "status.json",
    "health.json",
    "control-hub.json",
    "crash-state.json",
    "latency-test.json",
    "network.json",
    "nodes.json",
    "controllers.json",
    "calibration.json",
    "mirror.json",
    "dsp-node.json",
]

SENSITIVE_JSON_KEY_RE = re.compile(
    r"(password|passwd|passphrase|passcode|^pin$|_pin$|^hash$|_hash$|token|secret|psk|private_key|api_key)",
    re.IGNORECASE,
)
SENSITIVE_CONF_KEY_RE = re.compile(
    r"(PASSWORD|PASSWD|PASSPHRASE|PASSCODE|PIN|SECRET|TOKEN|PSK|PRIVATE_KEY|API_KEY|AUTH_KEY)",
    re.IGNORECASE,
)
INLINE_SECRET_RE = re.compile(
    r"((?:password|passwd|passphrase|pin|passcode|token|secret|psk|private_key)\s*[=:]\s*)(['\"]?)[^'\"\s,}]+(['\"]?)",
    re.IGNORECASE,
)
FORBIDDEN_EXTS = {
    ".key", ".wav", ".rf64", ".w64", ".flac", ".mp3", ".ogg",
    ".m4a", ".aiff", ".aif", ".opus", ".aac", ".pcm", ".raw",
}
PRIVATE_KEY_MARKER = "PRIVATE KEY-----"
BENIGN_CONF_KEYS = {"OLMS_KEY_LABEL", "OLMS_KEY_MOUNT", "OLMS_KEY_ENABLED"}

olms_version = sys.argv[1]
etc_dir = Path(os.environ.get("OLMS_ETC_DIR", sys.argv[2]))
run_dir = Path(os.environ.get("OLMS_RUN_DIR", sys.argv[3]))
reports_dir = Path(os.environ.get("OLMS_REPORTS_DIR", sys.argv[4]))
lib_dir = Path(sys.argv[5])
tools_dir = Path(sys.argv[6])
argv_rest = sys.argv[7:]

pid_file = Path(os.environ.get("OLMS_HEALTH_PID_FILE", str(run_dir / "health-guard.pid")))
skip_journalctl = os.environ.get("OLMS_SKIP_JOURNALCTL", "0") == "1"
skip_hw_probes = os.environ.get("OLMS_SKIP_HW_PROBES", "0") == "1"
hub_url = os.environ.get("OLMS_CONTROL_HUB_URL", "http://127.0.0.1:8090")
client_errors_file = os.environ.get("OLMS_CLIENT_ERRORS_FILE", "")


def parse_args():
    p = argparse.ArgumentParser(prog="olms bug-report", add_help=True)
    p.add_argument("--preview", action="store_true", help="List exact sanitized files without creating an archive")
    p.add_argument("--json", action="store_true", help="Output machine-readable JSON")
    p.add_argument("--out", default="", help="Output archive path, directory, or 'usb'")
    p.add_argument("--note", default="", help="Optional plain-text operator description")
    p.add_argument("--category", default="other", choices=VALID_CATEGORIES, help="Issue category")
    p.add_argument("--ack-crash", action="store_true", help="Acknowledge pending crash flag after successful export")
    return p.parse_args(argv_rest)


def collect_known_secrets() -> list:
    secrets = []
    auth_path = etc_dir / "auth.json"
    if auth_path.is_file():
        try:
            data = json.loads(auth_path.read_text(encoding="utf-8"))
        except Exception:
            data = None

        def walk(obj):
            if isinstance(obj, dict):
                for k, v in obj.items():
                    if isinstance(v, str) and len(v) >= 3 and SENSITIVE_JSON_KEY_RE.search(str(k)):
                        secrets.append(v)
                    else:
                        walk(v)
            elif isinstance(obj, list):
                for item in obj:
                    walk(item)

        if data is not None:
            walk(data)
    # Also scan .conf files for assigned secret values
    if etc_dir.is_dir():
        for cf in etc_dir.glob("*.conf"):
            try:
                for line in cf.read_text(encoding="utf-8", errors="replace").splitlines():
                    s = line.strip()
                    if not s or s.startswith("#") or "=" not in s:
                        continue
                    k, v = s.split("=", 1)
                    k = k.strip()
                    v = v.strip().strip('"').strip("'")
                    if k not in BENIGN_CONF_KEYS and len(v) >= 4 and SENSITIVE_CONF_KEY_RE.search(k):
                        secrets.append(v)
            except OSError:
                pass
    # Unique longest-first
    return sorted(set(secrets), key=len, reverse=True)


def sanitize_json_obj(obj, counter):
    if isinstance(obj, dict):
        out = {}
        for k, v in obj.items():
            if SENSITIVE_JSON_KEY_RE.search(str(k)) and v not in (None, "", False, True):
                out[k] = "[REDACTED]"
                counter[0] += 1
            else:
                out[k] = sanitize_json_obj(v, counter)
        return out
    if isinstance(obj, list):
        return [sanitize_json_obj(item, counter) for item in obj]
    return obj


def sanitize_conf_text(text: str, counter) -> str:
    out_lines = []
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#") or "=" not in line:
            out_lines.append(line)
            continue
        key_part, _val_part = line.split("=", 1)
        key = key_part.strip()
        if key not in BENIGN_CONF_KEYS and SENSITIVE_CONF_KEY_RE.search(key):
            out_lines.append(f'{key}="[REDACTED]"')
            counter[0] += 1
        else:
            out_lines.append(line)
    return "\n".join(out_lines) + ("\n" if text.endswith("\n") else "")


def sanitize_log_text(text: str, known_secrets: list, counter) -> str:
    for sec in known_secrets:
        if sec in text:
            text = text.replace(sec, "[REDACTED]")
            counter[0] += 1
    def _sub(m):
        counter[0] += 1
        return f"{m.group(1)}{m.group(2)}[REDACTED]{m.group(3)}"
    return INLINE_SECRET_RE.sub(_sub, text)


def write_staged(stage_dir: Path, rel: str, content: str) -> None:
    target = stage_dir / rel
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(content, encoding="utf-8")


def trigger_flight_recorder_flush() -> bool:
    fr_path = reports_dir / "flight-recorder-latest.json"
    before_mtime = fr_path.stat().st_mtime if fr_path.is_file() else 0.0
    triggered = False
    flush_req_file = run_dir / "flight-recorder.flush"
    try:
        if run_dir.is_dir():
            flush_req_file.write_text(f"{time.time()}\n", encoding="utf-8")
            os.chmod(flush_req_file, 0o664)
            triggered = True
    except OSError:
        pass
    if pid_file.is_file():
        try:
            pid = int(pid_file.read_text(encoding="utf-8").strip())
            os.kill(pid, signal.SIGUSR1)
            triggered = True
        except Exception:
            pass
    if not triggered:
        return False
    deadline = time.monotonic() + 0.5
    while time.monotonic() < deadline:
        if fr_path.is_file() and fr_path.stat().st_mtime > before_mtime:
            return True
        time.sleep(0.05)
    return False


def safe_run(cmd: list, timeout: int = 4) -> str:
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, check=False)
        return r.stdout + (("\n" + r.stderr) if r.stderr and r.returncode != 0 else "")
    except Exception as exc:
        return f"<unavailable: {exc}>\n"


def detect_usb_mount():
    # Prefer OLMS-KEY label or removable /run/media /media mount points
    candidates = []
    if Path("/proc/mounts").is_file():
        try:
            for ln in Path("/proc/mounts").read_text(encoding="utf-8").splitlines():
                parts = ln.split()
                if len(parts) < 3:
                    continue
                dev, mnt, fstype = parts[0], parts[1], parts[2]
                if not dev.startswith("/dev/sd"):
                    continue
                if mnt.startswith(("/run/media/", "/media/", "/mnt/")):
                    if mnt == "/mnt/olms-rec":
                        continue
                    candidates.append(Path(mnt))
        except OSError:
            pass
    for c in candidates:
        if "OLMS-KEY" in c.name.upper() and os.access(str(c), os.W_OK):
            return c
    for c in candidates:
        if c.is_dir() and os.access(str(c), os.W_OK):
            return c
    return None


def stage_bundle(stage_dir: Path, args, do_flush: bool):
    redactions = [0]
    known_secrets = collect_known_secrets()
    warnings = []

    if do_flush:
        trigger_flight_recorder_flush()

    now_iso = datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="seconds")
    meta = {
        "schema_version": 1,
        "olms_version": olms_version,
        "generated_at": now_iso,
        "category": args.category,
        "has_note": bool(args.note.strip()),
        "offline_first": True,
        "redaction_policy": "strip-secrets-keys-wifi-audio",
    }
    write_staged(stage_dir, "report-metadata.json", json.dumps(meta, indent=2) + "\n")

    if args.note.strip():
        clean_note = sanitize_log_text(args.note.strip(), known_secrets, redactions)
        write_staged(stage_dir, "operator-note.txt", clean_note + "\n")

    # 1. Versions
    cert_env = etc_dir / "certified-versions.env"
    if cert_env.is_file():
        write_staged(
            stage_dir,
            "versions/certified-versions.env",
            sanitize_conf_text(cert_env.read_text(encoding="utf-8", errors="replace"), redactions),
        )
    if not skip_hw_probes:
        ver_lines = [
            f"OLMS Core v{olms_version}",
            f"uname: {safe_run(['uname', '-a']).strip()}",
        ]
        if Path("/etc/os-release").is_file():
            ver_lines.append("--- /etc/os-release ---")
            ver_lines.append(Path("/etc/os-release").read_text(encoding="utf-8", errors="replace").strip())
        if shutil.which("jackd"):
            ver_lines.append("--- jackd ---")
            ver_lines.append(safe_run(["jackd", "--version"]).strip())
        write_staged(stage_dir, "versions/system-versions.txt", "\n".join(ver_lines) + "\n")

    # 2. Hardware
    if not skip_hw_probes:
        hw_parts = []
        if shutil.which("nproc"):
            hw_parts.append(f"nproc: {safe_run(['nproc', '--all']).strip()}")
        if Path("/proc/meminfo").is_file():
            mem_lines = [
                ln for ln in Path("/proc/meminfo").read_text(encoding="utf-8").splitlines()
                if ln.startswith(("MemTotal:", "MemAvailable:", "SwapTotal:"))
            ]
            hw_parts.extend(mem_lines)
        if shutil.which("df"):
            hw_parts.append("--- df -h / /mnt/olms-rec ---")
            hw_parts.append(safe_run(["df", "-h", "/"]).strip())
        if shutil.which("lscpu"):
            hw_parts.append("--- lscpu ---")
            hw_parts.append(safe_run(["lscpu"]).strip()[:4000])
        write_staged(stage_dir, "hardware/system-info.txt", "\n".join(hw_parts) + "\n")

        usb_tool = tools_dir / "olms-usb-topology.sh"
        if usb_tool.is_file():
            usb_out = safe_run([str(usb_tool)], timeout=5)
            write_staged(stage_dir, "hardware/usb-topology.txt", sanitize_log_text(usb_out, known_secrets, redactions))

    # 3. Sanitized /etc/olms configs (strictly NO .key, NO Wi-Fi PSKs, NO audio)
    if etc_dir.is_dir():
        for jf in sorted(etc_dir.glob("*.json")):
            if jf.suffix.lower() in FORBIDDEN_EXTS:
                continue
            try:
                raw_obj = json.loads(jf.read_text(encoding="utf-8"))
                clean_obj = sanitize_json_obj(raw_obj, redactions)
                write_staged(stage_dir, f"config/{jf.name}", json.dumps(clean_obj, indent=2) + "\n")
            except Exception:
                write_staged(stage_dir, f"config/{jf.name}", "<unparseable json skipped>\n")
        for cf in sorted(etc_dir.glob("*.conf")):
            if any(w in cf.name.lower() for w in ("wpa_supplicant", "wifi", "hotspot", "hostapd")):
                continue
            text = cf.read_text(encoding="utf-8", errors="replace")
            if PRIVATE_KEY_MARKER in text:
                continue
            write_staged(stage_dir, f"config/{cf.name}", sanitize_conf_text(text, redactions))
        ctrl_dir = etc_dir / "controllers"
        if ctrl_dir.is_dir():
            for jf in sorted(ctrl_dir.glob("*.json")):
                try:
                    raw_obj = json.loads(jf.read_text(encoding="utf-8"))
                    clean_obj = sanitize_json_obj(raw_obj, redactions)
                    write_staged(stage_dir, f"config/controllers/{jf.name}", json.dumps(clean_obj, indent=2) + "\n")
                except Exception:
                    pass
        tls_dir = etc_dir / "tls"
        if tls_dir.is_dir() and shutil.which("openssl"):
            for crt in sorted(tls_dir.glob("*.crt")):
                info = safe_run(["openssl", "x509", "-in", str(crt), "-noout", "-subject", "-issuer", "-dates"])
                write_staged(stage_dir, f"config/tls/{crt.name}.info.txt", info)

    # 4. Runtime /run/olms/*.json
    if run_dir.is_dir():
        for name in RUNTIME_JSON_FILES:
            rp = run_dir / name
            if rp.is_file():
                text = rp.read_text(encoding="utf-8", errors="replace")
                try:
                    obj = json.loads(text)
                    clean = sanitize_json_obj(obj, redactions)
                    write_staged(stage_dir, f"runtime/{name}", json.dumps(clean, indent=2) + "\n")
                except Exception:
                    write_staged(stage_dir, f"runtime/{name}", sanitize_log_text(text, known_secrets, redactions))

    # 5. Bounded journalctl excerpts
    if not skip_journalctl and shutil.which("journalctl"):
        for unit in OLMS_UNITS:
            out = safe_run(["journalctl", "-u", unit, "-n", "250", "--no-pager", "-o", "short-iso"], timeout=3)
            if out.strip() and "-- No entries --" not in out:
                clean = sanitize_log_text(out, known_secrets, redactions)
                write_staged(stage_dir, f"logs/{unit}.log", clean)

    # 6. Flight recorder snapshot
    fr_path = reports_dir / "flight-recorder-latest.json"
    if fr_path.is_file():
        write_staged(stage_dir, "flight-recorder/flight-recorder.json", fr_path.read_text(encoding="utf-8", errors="replace"))

    # 7. Crash summaries + sandbox events
    crashes_dir = reports_dir / "crashes"
    if crashes_dir.is_dir():
        recent = sorted(
            list(crashes_dir.glob("crash-*.json")) + list(crashes_dir.glob("crash-*.txt")),
            key=lambda p: p.stat().st_mtime,
            reverse=True,
        )[:MAX_CRASHES]
        for cf in recent:
            clean = sanitize_log_text(cf.read_text(encoding="utf-8", errors="replace"), known_secrets, redactions)
            write_staged(stage_dir, f"crashes/{cf.name}", clean)
        sbx = crashes_dir / "sandbox-events.jsonl"
        if sbx.is_file():
            raw = sbx.read_text(encoding="utf-8", errors="replace")[-524288:]
            write_staged(stage_dir, "crashes/sandbox-events.jsonl", sanitize_log_text(raw, known_secrets, redactions))

    # 8. Optional Web UI client error ring buffer (loopback only, never external)
    ce_json = None
    if client_errors_file and Path(client_errors_file).is_file():
        ce_json = Path(client_errors_file).read_text(encoding="utf-8", errors="replace")
    elif not skip_hw_probes:
        try:
            with urllib.request.urlopen(f"{hub_url}/api/v1/diagnostics/client-errors", timeout=1.0) as resp:
                if resp.status == 200:
                    ce_json = resp.read().decode("utf-8", errors="replace")
        except Exception:
            ce_json = None
    if ce_json:
        write_staged(stage_dir, "ui/client-errors.json", sanitize_log_text(ce_json, known_secrets, redactions))

    # Pre-archive self-audit gate
    audit_files = []
    for f in sorted(stage_dir.rglob("*")):
        if not f.is_file():
            continue
        rel = str(f.relative_to(stage_dir))
        if f.suffix.lower() in FORBIDDEN_EXTS:
            raise RuntimeError(f"Self-audit FAILED: forbidden extension in staged file {rel}")
        text = f.read_text(encoding="utf-8", errors="replace")
        if PRIVATE_KEY_MARKER in text:
            raise RuntimeError(f"Self-audit FAILED: private key material detected in {rel}")
        for sec in known_secrets:
            if sec and sec in text:
                raise RuntimeError(f"Self-audit FAILED: unredacted secret leaked into {rel}")
        audit_files.append({"path": rel, "size_bytes": f.stat().st_size})

    return audit_files, redactions[0], warnings


def dir_total_bytes(path: Path) -> int:
    total = 0
    if not path.is_dir():
        return 0
    for f in path.rglob("*"):
        if f.is_file():
            try:
                total += f.stat().st_size
            except OSError:
                pass
    return total


def prune_reports() -> None:
    bundles_dir = reports_dir / "bundles"
    crashes_dir = reports_dir / "crashes"
    if bundles_dir.is_dir():
        bundles = sorted(bundles_dir.glob("olms-bug-report-*.tar.gz"), key=lambda p: p.stat().st_mtime, reverse=True)
        for old in bundles[MAX_BUNDLES:]:
            try:
                old.unlink()
            except OSError:
                pass
    if crashes_dir.is_dir():
        for pat in ("crash-*.json", "crash-*.txt"):
            files = sorted(crashes_dir.glob(pat), key=lambda p: p.stat().st_mtime, reverse=True)
            for old in files[MAX_CRASHES:]:
                try:
                    old.unlink()
                except OSError:
                    pass
    # Hard 50 MB footprint cap
    while dir_total_bytes(reports_dir) > MAX_TOTAL_REPORTS_BYTES:
        candidates = []
        if bundles_dir.is_dir():
            candidates.extend(bundles_dir.glob("olms-bug-report-*.tar.gz"))
        if crashes_dir.is_dir():
            candidates.extend(crashes_dir.glob("crash-*.json"))
            candidates.extend(crashes_dir.glob("crash-*.txt"))
        if not candidates:
            break
        candidates.sort(key=lambda p: p.stat().st_mtime)
        try:
            candidates[0].unlink()
        except OSError:
            break


args = parse_args()

with tempfile.TemporaryDirectory(prefix="olms-bugreport-") as td:
    stage = Path(td)
    os.chmod(stage, 0o700)
    files, redaction_count, warnings = stage_bundle(stage, args, do_flush=not args.preview)
    total_uncompressed = sum(x["size_bytes"] for x in files)

    if args.preview:
        payload = {
            "preview": True,
            "file_count": len(files),
            "total_bytes": total_uncompressed,
            "redactions_applied": redaction_count,
            "warnings": warnings,
            "files": files,
        }
        if args.json:
            print(json.dumps(payload, indent=2))
        else:
            print(f"OLMS Bug Report Preview ({len(files)} files, {total_uncompressed} bytes uncompressed, {redaction_count} redactions):")
            for item in files:
                print(f"  {item['size_bytes']:>8}  {item['path']}")
            print("No archive created (--preview). Offline-first: nothing sent.")
        sys.exit(0)

    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S")
    default_name = f"olms-bug-report-{stamp}.tar.gz"
    bundles_dir = reports_dir / "bundles"
    bundles_dir.mkdir(parents=True, exist_ok=True)

    if not args.out:
        out_path = bundles_dir / default_name
    elif args.out == "usb":
        usb_mnt = detect_usb_mount()
        if not usb_mnt:
            sys.stderr.write("[OLMS ERROR] No writable USB flash drive detected.\n")
            sys.exit(1)
        out_path = usb_mnt / default_name
        warnings.append("Saved to USB drive — verify shared USB controller safety before live show (olms usb-topology).")
    else:
        cand = Path(args.out)
        if cand.is_dir() or args.out.endswith("/"):
            cand.mkdir(parents=True, exist_ok=True)
            out_path = cand / default_name
        else:
            cand.parent.mkdir(parents=True, exist_ok=True)
            out_path = cand

    tmp_archive = out_path.parent / f".{out_path.name}.tmp"
    with tarfile.open(tmp_archive, "w:gz") as tf:
        for item in files:
            src = stage / item["path"]
            tf.add(src, arcname=f"olms-bug-report/{item['path']}")
    os.chmod(tmp_archive, 0o664)
    os.replace(tmp_archive, out_path)

    prune_reports()

    if args.ack_crash:
        cr = lib_dir / "crash-recorder.sh"
        if cr.is_file():
            subprocess.run([str(cr), "ack"], capture_output=True, check=False)

    size_bytes = out_path.stat().st_size
    result = {
        "ok": True,
        "archive_path": str(out_path),
        "filename": out_path.name,
        "size_bytes": size_bytes,
        "file_count": len(files),
        "redactions_applied": redaction_count,
        "warnings": warnings,
    }
    if args.json:
        print(json.dumps(result))
    else:
        print(f"[OLMS] Sanitized bug report created: {out_path} ({size_bytes} bytes, {len(files)} files, {redaction_count} redactions)")
        for w in warnings:
            print(f"[OLMS WARN] {w}")
        print("[OLMS] Offline-first: attach manually to bugs@openlivemixingsystem.org or GitHub Issues.")
EOF_PY
