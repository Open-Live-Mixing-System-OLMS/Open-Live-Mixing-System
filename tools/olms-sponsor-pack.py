#!/usr/bin/env python3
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

"""OLMS offline Founding Angels sponsor pack builder, verifier & atomic manager.

Pure Python 3 stdlib implementation obeying sponsor-assets-sync.md:
- Strict hasJson: true filter (image-only placeholder slots are skipped)
- Hard cap of 100 slots/skins matching the A1-J10 grid
- Locally pre-generated QR SVGs (via olms_qr.py) including become-an-angel
- SHA-256 verification, atomic current/ symlink swap & rollback
- SHOW MODE guard forbidding live installs/network calls
- Dual-mirror failover sync (openlivemixingsystem.org -> GitHub fallback)
- Optional best-effort OLMS-KEY USB Show Key tarball cache
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import io
import json
import os
import re
import shutil
import sys
import tarfile
import tempfile
import unicodedata
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import olms_qr  # noqa: E402

SCHEMA_VERSION = 1
MAX_SPONSORS = 100
REQUIRED_LANGS = ("en", "it", "es", "fr", "de", "pt")
ALLOWED_IMG_EXTS = (".png", ".jpg", ".jpeg", ".webp", ".svg", ".gif")
COORD_RE = re.compile(r"^([A-J])(10|[1-9])$")

BECOME_ANGEL_URL = "https://openlivemixingsystem.org/become-an-angel.html"
EMPTY_SLOT_CTA_LABELS = {
    "en": "This space can be yours — Click here",
    "it": "Questo spazio può essere tuo — Clicca qui",
    "es": "Este espacio puede ser tuyo — Haz clic aquí",
    "fr": "Cet espace peut être le vôtre — Cliquez ici",
    "de": "Dieser Platz kann Ihrer sein — Hier klicken",
    "pt": "Este espaço pode ser seu — Clique aqui",
}

DEFAULT_ROOT = Path("/var/lib/olms/sponsor-pack")
DEFAULT_STATUS_FILE = Path("/run/olms/status.json")
DEFAULT_PRIMARY_MANIFEST_URL = "https://openlivemixingsystem.org/sponsor-pack/manifest.json"
DEFAULT_FALLBACK_MANIFEST_URL = (
    "https://raw.githubusercontent.com/magonano/OLMS-Core/main/assets/founding-angels/dist/manifest.json"
)
DEFAULT_OLMS_KEY_MOUNT = Path(os.environ.get("OLMS_KEY_MOUNT", "/mnt/olms-key"))


class PackError(RuntimeError):
    """Raised when sponsor pack build/verification/install fails."""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def coord_sort_key(coord: str) -> Tuple[str, int]:
    m = COORD_RE.match(coord)
    if not m:
        return ("Z", 99)
    return (m.group(1), int(m.group(2)))


def slugify(name: str) -> str:
    normalized = unicodedata.normalize("NFKD", name)
    ascii_only = normalized.encode("ascii", "ignore").decode("ascii")
    slug = re.sub(r"[^a-z0-9]+", "-", ascii_only.lower()).strip("-")
    slug = re.sub(r"-{2,}", "-", slug)
    if not slug:
        raise PackError(f"Cannot derive valid slug from sponsor name: {name!r}")
    return slug


def safe_rel_path(rel: str, label: str) -> Path:
    if not isinstance(rel, str) or not rel or rel.startswith("/"):
        raise PackError(f"Unsafe path for {label}: {rel!r}")
    p = Path(rel)
    if p.is_absolute() or ".." in p.parts or "." in p.parts:
        raise PackError(f"Unsafe relative path for {label}: {rel!r}")
    return p


def safe_extract_tarball(tarball_path: Path, dest_dir: Path) -> None:
    dest_resolved = dest_dir.resolve()
    with tarfile.open(tarball_path, "r:gz") as tf:
        for member in tf.getmembers():
            if member.issym() or member.islnk() or member.isdev() or member.isfifo():
                raise PackError(f"Rejected disallowed archive member type: {member.name!r}")
            name = member.name
            if name.startswith("/") or name.startswith("\\"):
                raise PackError(f"Rejected absolute archive member path: {name!r}")
            parts = Path(name).parts
            if ".." in parts:
                raise PackError(f"Rejected parent-traversal archive member: {name!r}")
            target = (dest_resolved / name).resolve()
            if target != dest_resolved and dest_resolved not in target.parents:
                raise PackError(f"Rejected escaping archive member: {name!r}")
        for member in tf.getmembers():
            if member.isdir():
                (dest_resolved / member.name).mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                out_path = dest_resolved / member.name
                out_path.parent.mkdir(parents=True, exist_ok=True)
                src_fh = tf.extractfile(member)
                if src_fh is None:
                    raise PackError(f"Failed to read archive member: {member.name!r}")
                with src_fh, out_path.open("wb") as dst_fh:
                    shutil.copyfileobj(src_fh, dst_fh)
                os.chmod(out_path, 0o644)


def parse_version_safe(version: str) -> str:
    safe = re.sub(r"[^A-Za-z0-9._-]+", "-", version.strip()).strip("-.")
    if not safe:
        raise PackError(f"Invalid pack version: {version!r}")
    return safe


def is_show_mode_active(status_file: Path) -> bool:
    if not status_file.is_file():
        return False
    try:
        data = json.loads(status_file.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return False
    return str(data.get("op_state", "")).lower() == "show" and bool(data.get("ready", False))


def populate_fixture_source(src_dir: Path) -> None:
    """Generate a synthetic Founding Angels fixture dataset for offline dev tests."""
    slots_dir = src_dir / "slots"
    skins_dir = src_dir / "skins"
    slots_dir.mkdir(parents=True, exist_ok=True)
    skins_dir.mkdir(parents=True, exist_ok=True)

    (src_dir / "NOTICE").write_text(
        "OLMS synthetic test fixture sponsor pack.\n"
        "Code and CSS are GPLv3; fixture brand marks are dummy placeholders.\n",
        encoding="utf-8",
    )
    (src_dir / "LICENSE-BRANDS.md").write_text(
        "# Fixture Brand Carve-Out\nSynthetic test entries for air-gapped OLMS verification.\n",
        encoding="utf-8",
    )

    fixtures = [
        {
            "coord": "A1",
            "name": "DummyAudio",
            "slug": "dummyaudio",
            "url": "https://example.invalid/dummyaudio",
            "accent": "#22AA88",
            "soft": "#44CCAA",
            "glow": "rgba(34, 170, 136, 0.35)",
            "bg": "#111615",
            "surface": "#18201E",
            "label": "DA",
        },
        {
            "coord": "C3",
            "name": "SynthLab",
            "slug": "synthlab",
            "url": "https://example.invalid/synthlab",
            "accent": "#D97B29",
            "soft": "#F09B4B",
            "glow": "rgba(217, 123, 41, 0.35)",
            "bg": "#171310",
            "surface": "#221C17",
            "label": "SL",
        },
    ]

    for item in fixtures:
        coord = item["coord"]
        meta = {
            "name": item["name"],
            "url": item["url"],
            "descriptions": {
                "en": f"{item['name']} synthetic fixture sponsor for OLMS offline testing.",
                "it": f"{item['name']} sponsor fittizio di test per verifica offline OLMS.",
                "es": f"{item['name']} patrocinador ficticio de prueba para OLMS offline.",
                "fr": f"{item['name']} sponsor fictif de test pour vérification hors ligne OLMS.",
                "de": f"{item['name']} synthetischer Test-Sponsor für OLMS Offline-Prüfung.",
                "pt": f"{item['name']} patrocinador fictício de teste para OLMS offline.",
            },
        }
        (slots_dir / f"{coord}.json").write_text(
            json.dumps(meta, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
        )
        svg = (
            '<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">'
            f'<rect width="256" height="256" rx="28" fill="{item["surface"]}" stroke="{item["accent"]}" stroke-width="8"/>'
            f'<text x="128" y="150" font-family="sans-serif" font-size="88" font-weight="700" '
            f'text-anchor="middle" fill="{item["soft"]}">{item["label"]}</text>'
            '</svg>\n'
        )
        (slots_dir / f"{coord}.svg").write_text(svg, encoding="utf-8")

        css = (
            "/*\n * Copyright (C) 2026 Francesco Nano\n *\n"
            " * GPLv3 — Synthetic fixture raw color skin\n */\n\n"
            f':root[data-olms-skin="{item["slug"]}"],\nbody[data-olms-skin="{item["slug"]}"] {{\n'
            f'    --olms-bg: {item["bg"]};\n'
            f'    --olms-surface: {item["surface"]};\n'
            '    --olms-surface-alt: #25292E;\n'
            '    --olms-border: #333A42;\n'
            '    --olms-text: #F0F3F5;\n'
            '    --olms-text-muted: #9BA6B2;\n'
            f'    --olms-accent: {item["accent"]};\n'
            f'    --olms-accent-soft: {item["soft"]};\n'
            f'    --olms-accent-glow: {item["glow"]};\n'
            f'    --olms-fader-fill: {item["accent"]};\n'
            '    --olms-fader-cap: #F2F6F8;\n'
            '    --olms-ok: #27B86A;\n'
            '    --olms-warn: #E8A838;\n'
            '    --olms-danger: #E04646;\n'
            '}\n'
        )
        (skins_dir / f"{item['slug']}.css").write_text(css, encoding="utf-8")


def _find_slot_image(slots_dir: Path, coord: str) -> Optional[Path]:
    for ext in ALLOWED_IMG_EXTS:
        for candidate in (slots_dir / f"{coord}{ext}", slots_dir / f"{coord}{ext.upper()}"):
            if candidate.is_file():
                return candidate
    return None


def _parse_span(raw_span: Any) -> Dict[str, int]:
    if raw_span is None:
        return {"cols": 1, "rows": 1}
    if not isinstance(raw_span, dict):
        raise PackError(f"Invalid span object: {raw_span!r}")
    cols = raw_span.get("cols", 1)
    rows = raw_span.get("rows", 1)
    if not isinstance(cols, int) or not isinstance(rows, int) or cols < 1 or rows < 1 or cols > 10 or rows > 10:
        raise PackError(f"Invalid span dimensions: {raw_span!r}")
    return {"cols": cols, "rows": rows}


def _create_deterministic_tarball(pack_dir: Path, tarball_path: Path) -> str:
    tarball_path.parent.mkdir(parents=True, exist_ok=True)
    files: List[Path] = sorted(
        (p for p in pack_dir.rglob("*") if p.is_file()),
        key=lambda p: p.relative_to(pack_dir).as_posix(),
    )
    tmp_path = tarball_path.with_suffix(tarball_path.suffix + f".tmp-{os.getpid()}")
    try:
        with tarfile.open(tmp_path, "w:gz", format=tarfile.USTAR_FORMAT) as tf:
            for file_path in files:
                rel = file_path.relative_to(pack_dir).as_posix()
                info = tarfile.TarInfo(name=rel)
                data = file_path.read_bytes()
                info.size = len(data)
                info.mode = 0o644
                info.uid = 0
                info.gid = 0
                info.uname = ""
                info.gname = ""
                info.mtime = 0
                tf.addfile(info, io.BytesIO(data))
        os.replace(tmp_path, tarball_path)
    finally:
        if tmp_path.exists():
            tmp_path.unlink()

    digest = sha256_file(tarball_path)
    sha_file = Path(str(tarball_path) + ".sha256")
    sha_file.write_text(f"{digest}  {tarball_path.name}\n", encoding="utf-8")
    return digest


def build_pack(
    source_dir: Path,
    out_dir: Path,
    tarball_path: Optional[Path] = None,
    explicit_version: Optional[str] = None,
) -> Dict[str, Any]:
    slots_dir = source_dir / "slots"
    skins_dir = source_dir / "skins"
    if not slots_dir.is_dir():
        raise PackError(f"Source slots directory not found: {slots_dir}")

    # Collect strictly verified hasJson: true coordinates
    json_files = sorted(slots_dir.glob("*.json"))
    valid_entries: List[Tuple[str, Path, Path, Dict[str, Any]]] = []
    seen_coords = set()

    for jf in json_files:
        coord = jf.stem.upper()
        if not COORD_RE.match(coord):
            continue
        if coord in seen_coords:
            raise PackError(f"Duplicate sponsor coordinate detected: {coord}")
        img_path = _find_slot_image(slots_dir, coord)
        if img_path is None:
            continue
        try:
            meta = json.loads(jf.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            raise PackError(f"Invalid JSON in {jf}: {exc}") from exc
        if not isinstance(meta, dict):
            raise PackError(f"Expected JSON object in {jf}")
        name = meta.get("name")
        url = meta.get("url")
        descs = meta.get("descriptions")
        if not isinstance(name, str) or not name.strip():
            raise PackError(f"Missing sponsor name in {jf}")
        if not isinstance(url, str) or not url.startswith(("https://", "http://")):
            raise PackError(f"Invalid sponsor url in {jf}: {url!r}")
        if not isinstance(descs, dict):
            raise PackError(f"Missing descriptions dict in {jf}")
        for lang in REQUIRED_LANGS:
            val = descs.get(lang)
            if not isinstance(val, str) or not val.strip():
                raise PackError(f"Missing '{lang}' description in {jf}")
        seen_coords.add(coord)
        valid_entries.append((coord, jf, img_path, meta))

    if len(valid_entries) > MAX_SPONSORS:
        raise PackError(f"Too many sponsors ({len(valid_entries)} > max {MAX_SPONSORS})")

    valid_entries.sort(key=lambda item: coord_sort_key(item[0]))

    if out_dir.exists():
        shutil.rmtree(out_dir)
    (out_dir / "logos").mkdir(parents=True, exist_ok=True)
    (out_dir / "qr").mkdir(parents=True, exist_ok=True)
    (out_dir / "skins").mkdir(parents=True, exist_ok=True)

    # Legal notices (GPLv3 §7 brand carve-out)
    for notice_name in ("NOTICE", "LICENSE-BRANDS.md"):
        src_notice = source_dir / notice_name
        if src_notice.is_file():
            shutil.copy2(src_notice, out_dir / notice_name)

    # Empty-slot CTA QR code
    cta_qr_rel = "qr/become-an-angel.svg"
    cta_qr_bytes = olms_qr.qr_to_svg(BECOME_ANGEL_URL).encode("utf-8")
    (out_dir / cta_qr_rel).write_bytes(cta_qr_bytes)
    cta_qr_sha = sha256_bytes(cta_qr_bytes)

    sponsors_out: List[Dict[str, Any]] = []
    version_hasher = hashlib.sha256()
    version_hasher.update(cta_qr_sha.encode("ascii"))

    for coord, _jf, img_path, meta in valid_entries:
        name = meta["name"].strip()
        url = meta["url"].strip()
        slug = slugify(name)
        ext = img_path.suffix.lower()

        # Copy logo
        img_rel = f"logos/{coord}{ext}"
        dst_img = out_dir / img_rel
        shutil.copy2(img_path, dst_img)
        os.chmod(dst_img, 0o644)
        img_sha = sha256_file(dst_img)

        # Generate local QR SVG
        qr_rel = f"qr/{coord}.svg"
        qr_bytes = olms_qr.qr_to_svg(url).encode("utf-8")
        (out_dir / qr_rel).write_bytes(qr_bytes)
        qr_sha = sha256_bytes(qr_bytes)

        # Copy optional raw color CSS skin
        raw_css_rel: Optional[str] = None
        raw_css_sha: Optional[str] = None
        src_css = skins_dir / f"{slug}.css"
        if src_css.is_file():
            raw_css_rel = f"skins/{slug}.css"
            dst_css = out_dir / raw_css_rel
            shutil.copy2(src_css, dst_css)
            os.chmod(dst_css, 0o644)
            raw_css_sha = sha256_file(dst_css)

        descs_clean = {lang: meta["descriptions"][lang].strip() for lang in REQUIRED_LANGS}
        span = _parse_span(meta.get("span"))

        entry = {
            "coord": coord,
            "slug": slug,
            "hasJson": True,
            "name": name,
            "url": url,
            "img": img_rel,
            "sha256": img_sha,
            "qr": qr_rel,
            "qr_sha256": qr_sha,
            "descriptions": descs_clean,
            "span": span,
            "skin": {
                "brand_label": f"Skin powered by {name}",
                "raw_css": raw_css_rel,
                "raw_css_sha256": raw_css_sha,
                "deluxe_dir": None,
            },
        }
        sponsors_out.append(entry)
        version_hasher.update(coord.encode("ascii"))
        version_hasher.update(img_sha.encode("ascii"))
        version_hasher.update(qr_sha.encode("ascii"))
        if raw_css_sha:
            version_hasher.update(raw_css_sha.encode("ascii"))
        version_hasher.update(json.dumps(descs_clean, sort_keys=True, ensure_ascii=False).encode("utf-8"))

    now_utc = dt.datetime.now(dt.timezone.utc)
    if explicit_version:
        pack_version = parse_version_safe(explicit_version)
    else:
        pack_version = f"{now_utc.strftime('%Y.%m.%d')}-{version_hasher.hexdigest()[:8]}"

    manifest = {
        "schema_version": SCHEMA_VERSION,
        "pack_version": pack_version,
        "generated_at": now_utc.strftime("%Y-%m-%dT%H:%M:%SZ"),
        "empty_slot_cta": {
            "url": BECOME_ANGEL_URL,
            "qr": cta_qr_rel,
            "qr_sha256": cta_qr_sha,
            "labels": dict(EMPTY_SLOT_CTA_LABELS),
        },
        "sponsors": sponsors_out,
    }
    manifest_path = out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    os.chmod(manifest_path, 0o644)

    result: Dict[str, Any] = {
        "status": "built",
        "pack_version": pack_version,
        "out_dir": str(out_dir),
        "sponsor_count": len(sponsors_out),
        "skin_count": sum(1 for s in sponsors_out if s["skin"]["raw_css"]),
        "qr_count": len(sponsors_out) + 1,
    }
    if tarball_path is not None:
        tb_sha = _create_deterministic_tarball(out_dir, tarball_path)
        result["tarball"] = str(tarball_path)
        result["tarball_sha256"] = tb_sha
    return result


def verify_pack_dir(pack_dir: Path) -> Dict[str, Any]:
    manifest_path = pack_dir / "manifest.json"
    if not manifest_path.is_file():
        raise PackError(f"Missing manifest.json in {pack_dir}")
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise PackError(f"Corrupt manifest.json: {exc}") from exc

    if not isinstance(manifest, dict):
        raise PackError("manifest.json root must be an object")
    if manifest.get("schema_version") != SCHEMA_VERSION:
        raise PackError(f"Unsupported schema_version: {manifest.get('schema_version')!r}")
    pack_version = manifest.get("pack_version")
    if not isinstance(pack_version, str) or not pack_version.strip():
        raise PackError("Missing or invalid pack_version")

    cta = manifest.get("empty_slot_cta")
    if not isinstance(cta, dict):
        raise PackError("Missing empty_slot_cta block")
    cta_url = cta.get("url")
    if not isinstance(cta_url, str) or not cta_url.startswith(("https://", "http://")):
        raise PackError(f"Invalid empty_slot_cta.url: {cta_url!r}")
    cta_qr_rel = safe_rel_path(cta.get("qr"), "empty_slot_cta.qr")
    cta_qr_path = pack_dir / cta_qr_rel
    if not cta_qr_path.is_file():
        raise PackError(f"Missing empty_slot_cta QR file: {cta_qr_rel}")
    actual_cta_sha = sha256_file(cta_qr_path)
    if actual_cta_sha != cta.get("qr_sha256"):
        raise PackError(f"SHA-256 mismatch for {cta_qr_rel}")
    cta_labels = cta.get("labels")
    if not isinstance(cta_labels, dict):
        raise PackError("Missing empty_slot_cta.labels")
    for lang in REQUIRED_LANGS:
        if not isinstance(cta_labels.get(lang), str) or not cta_labels[lang].strip():
            raise PackError(f"Missing empty_slot_cta label for '{lang}'")

    sponsors = manifest.get("sponsors")
    if not isinstance(sponsors, list):
        raise PackError("manifest.sponsors must be a list")
    if len(sponsors) > MAX_SPONSORS:
        raise PackError(f"Sponsor count exceeds limit ({len(sponsors)} > {MAX_SPONSORS})")

    seen_coords = set()
    skin_count = 0
    for idx, sp in enumerate(sponsors):
        if not isinstance(sp, dict):
            raise PackError(f"Sponsor entry #{idx} is not an object")
        coord = sp.get("coord")
        if not isinstance(coord, str) or not COORD_RE.match(coord):
            raise PackError(f"Invalid sponsor coordinate: {coord!r}")
        if coord in seen_coords:
            raise PackError(f"Duplicate sponsor coordinate: {coord}")
        seen_coords.add(coord)
        if sp.get("hasJson") is not True:
            raise PackError(f"Sponsor {coord} missing hasJson: true invariant")
        for key in ("slug", "name", "url"):
            if not isinstance(sp.get(key), str) or not sp[key].strip():
                raise PackError(f"Sponsor {coord} missing valid '{key}'")

        descs = sp.get("descriptions")
        if not isinstance(descs, dict):
            raise PackError(f"Sponsor {coord} missing descriptions")
        for lang in REQUIRED_LANGS:
            if not isinstance(descs.get(lang), str) or not descs[lang].strip():
                raise PackError(f"Sponsor {coord} missing '{lang}' description")

        # Image checksum
        img_rel = safe_rel_path(sp.get("img"), f"{coord}.img")
        img_path = pack_dir / img_rel
        if not img_path.is_file():
            raise PackError(f"Sponsor {coord} missing logo file: {img_rel}")
        if sha256_file(img_path) != sp.get("sha256"):
            raise PackError(f"SHA-256 mismatch for sponsor {coord} logo ({img_rel})")

        # QR checksum
        qr_rel = safe_rel_path(sp.get("qr"), f"{coord}.qr")
        qr_path = pack_dir / qr_rel
        if not qr_path.is_file():
            raise PackError(f"Sponsor {coord} missing QR file: {qr_rel}")
        if sha256_file(qr_path) != sp.get("qr_sha256"):
            raise PackError(f"SHA-256 mismatch for sponsor {coord} QR ({qr_rel})")

        # Optional skin CSS checksum
        skin = sp.get("skin")
        if skin is not None:
            if not isinstance(skin, dict):
                raise PackError(f"Sponsor {coord} has invalid skin block")
            raw_css = skin.get("raw_css")
            if raw_css is not None:
                css_rel = safe_rel_path(raw_css, f"{coord}.skin.raw_css")
                css_path = pack_dir / css_rel
                if not css_path.is_file():
                    raise PackError(f"Sponsor {coord} missing skin CSS: {css_rel}")
                if sha256_file(css_path) != skin.get("raw_css_sha256"):
                    raise PackError(f"SHA-256 mismatch for sponsor {coord} skin CSS ({css_rel})")
                skin_count += 1

    return {
        "valid": True,
        "pack_version": pack_version,
        "schema_version": SCHEMA_VERSION,
        "sponsor_count": len(sponsors),
        "coords": [s["coord"] for s in sponsors],
        "skin_count": skin_count,
        "skins": [s["slug"] for s in sponsors if (s.get("skin") or {}).get("raw_css")],
        "qr_count": len(sponsors) + 1,
        "manifest": manifest,
    }


def verify_source(target: Path) -> Dict[str, Any]:
    if target.is_dir():
        res = verify_pack_dir(target)
        res.pop("manifest", None)
        return res
    if target.is_file():
        with tempfile.TemporaryDirectory(prefix="olms-sp-verify-") as td:
            tmp_dir = Path(td)
            safe_extract_tarball(target, tmp_dir)
            res = verify_pack_dir(tmp_dir)
            res.pop("manifest", None)
            return res
    raise PackError(f"Sponsor pack target not found: {target}")


def _chmod_tree(root: Path) -> None:
    os.chmod(root, 0o755)
    for dirpath, dirnames, filenames in os.walk(root):
        for d in dirnames:
            os.chmod(Path(dirpath) / d, 0o755)
        for f in filenames:
            os.chmod(Path(dirpath) / f, 0o644)


def _dir_fingerprint(pack_dir: Path) -> str:
    h = hashlib.sha256()
    for p in sorted(pack_dir.rglob("*"), key=lambda x: x.relative_to(pack_dir).as_posix()):
        if p.is_file():
            h.update(p.relative_to(pack_dir).as_posix().encode("utf-8"))
            h.update(sha256_file(p).encode("ascii"))
    return h.hexdigest()


def _mirror_to_olms_key(tarball_path: Optional[Path]) -> Optional[str]:
    if tarball_path is None or not tarball_path.is_file():
        return None
    try:
        if not DEFAULT_OLMS_KEY_MOUNT.is_dir() or not os.path.ismount(DEFAULT_OLMS_KEY_MOUNT):
            return None
        if not os.access(DEFAULT_OLMS_KEY_MOUNT, os.W_OK):
            return None
        cache_dir = DEFAULT_OLMS_KEY_MOUNT / "olms-sponsor-pack"
        cache_dir.mkdir(parents=True, exist_ok=True)
        dst = cache_dir / tarball_path.name
        tmp = cache_dir / f".{tarball_path.name}.tmp-{os.getpid()}"
        shutil.copy2(tarball_path, tmp)
        os.replace(tmp, dst)
        return str(dst)
    except OSError:
        return None


def _read_installed_manifest(root: Path) -> Optional[Dict[str, Any]]:
    cur = root / "current" / "manifest.json"
    if not cur.is_file():
        return None
    try:
        return json.loads(cur.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None


def install_pack(
    source: Path,
    root: Path,
    status_file: Path,
    allow_in_show_mode: bool = False,
    if_missing_or_newer: bool = False,
) -> Dict[str, Any]:
    if not allow_in_show_mode and is_show_mode_active(status_file):
        raise PackError("Refusing to install sponsor pack during live SHOW MODE (switch to CONFIG MODE first).")

    if not source.exists():
        raise PackError(f"Install source not found: {source}")

    root.mkdir(parents=True, exist_ok=True)
    staging = root / f".staging-{os.getpid()}"
    if staging.exists():
        shutil.rmtree(staging)

    current_link = root / "current"
    prev_target_name: Optional[str] = None
    if current_link.is_symlink():
        prev_target_name = os.readlink(current_link)

    try:
        staging.mkdir(parents=True, exist_ok=True)
        source_tarball: Optional[Path] = None
        if source.is_dir():
            for child in source.iterdir():
                dst = staging / child.name
                if child.is_dir():
                    shutil.copytree(child, dst)
                elif child.is_file():
                    shutil.copy2(child, dst)
        elif source.is_file():
            source_tarball = source
            safe_extract_tarball(source, staging)
        else:
            raise PackError(f"Unsupported source type: {source}")

        verified = verify_pack_dir(staging)
        new_version = verified["pack_version"]
        new_safe_ver = parse_version_safe(new_version)

        existing = _read_installed_manifest(root)
        if if_missing_or_newer and existing is not None:
            cur_ver = str(existing.get("pack_version", ""))
            if cur_ver == new_version or cur_ver > new_version:
                shutil.rmtree(staging)
                return {
                    "status": "skipped",
                    "reason": "already_up_to_date",
                    "installed_version": cur_ver,
                    "candidate_version": new_version,
                }

        _chmod_tree(staging)
        dest_dir = root / f"pack-{new_safe_ver}"
        if dest_dir.exists():
            if _dir_fingerprint(dest_dir) == _dir_fingerprint(staging):
                shutil.rmtree(staging)
            else:
                suffix = _dir_fingerprint(staging)[:8]
                dest_dir = root / f"pack-{new_safe_ver}-{suffix}"
                if dest_dir.exists():
                    shutil.rmtree(dest_dir)
                os.rename(staging, dest_dir)
        else:
            os.rename(staging, dest_dir)

        # Atomic symlink swap
        tmp_link = root / f".current.tmp-{os.getpid()}"
        if tmp_link.exists() or tmp_link.is_symlink():
            tmp_link.unlink()
        os.symlink(dest_dir.name, tmp_link)
        os.replace(tmp_link, current_link)

        # Prune older pack-* directories keeping active + 1 previous for rollback
        keep_names = {dest_dir.name}
        if prev_target_name and prev_target_name != dest_dir.name:
            keep_names.add(Path(prev_target_name).name)
        for entry in sorted(root.glob("pack-*")):
            if entry.is_dir() and entry.name not in keep_names:
                shutil.rmtree(entry, ignore_errors=True)

        olms_key_copy = _mirror_to_olms_key(source_tarball)
        return {
            "status": "installed",
            "pack_version": new_version,
            "active_dir": str(dest_dir),
            "previous": prev_target_name,
            "sponsor_count": verified["sponsor_count"],
            "skin_count": verified["skin_count"],
            "olms_key_cached": olms_key_copy,
        }
    except Exception:
        if staging.exists():
            shutil.rmtree(staging, ignore_errors=True)
        raise


def _fetch_bytes(url: str, timeout: float) -> bytes:
    req = urllib.request.Request(url, headers={"User-Agent": "OLMS-SponsorPack/1.0"})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def sync_pack(
    root: Path,
    status_file: Path,
    primary_url: str,
    fallback_url: str,
    check_only: bool = False,
    timeout: float = 8.0,
) -> Dict[str, Any]:
    if is_show_mode_active(status_file):
        raise PackError("Refusing to perform network sync during live SHOW MODE (switch to CONFIG MODE first).")

    existing = _read_installed_manifest(root)
    installed_ver = str(existing.get("pack_version", "")) if existing else None

    checked: List[Dict[str, str]] = []
    remote_manifest: Optional[Dict[str, Any]] = None
    active_mirror: Optional[str] = None

    for mirror_url in (primary_url, fallback_url):
        if not mirror_url:
            continue
        try:
            raw = _fetch_bytes(mirror_url, timeout=timeout)
            parsed = json.loads(raw.decode("utf-8"))
            if isinstance(parsed, dict) and parsed.get("schema_version") == SCHEMA_VERSION:
                remote_manifest = parsed
                active_mirror = mirror_url
                checked.append({"url": mirror_url, "result": "ok"})
                break
            checked.append({"url": mirror_url, "result": "invalid_manifest"})
        except (urllib.error.URLError, TimeoutError, OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
            checked.append({"url": mirror_url, "result": f"unreachable: {exc}"})

    if remote_manifest is None or active_mirror is None:
        return {
            "status": "offline",
            "installed_version": installed_ver,
            "checked_mirrors": checked,
        }

    remote_ver = str(remote_manifest.get("pack_version", ""))
    if installed_ver and remote_ver <= installed_ver:
        return {
            "status": "up_to_date",
            "installed_version": installed_ver,
            "remote_version": remote_ver,
            "mirror": active_mirror,
            "checked_mirrors": checked,
        }

    if check_only:
        return {
            "status": "update_available",
            "installed_version": installed_ver,
            "remote_version": remote_ver,
            "mirror": active_mirror,
            "checked_mirrors": checked,
        }

    tarball_name = str(remote_manifest.get("tarball") or f"sponsor-pack-{remote_ver}.tar.gz")
    if tarball_name.startswith("/") or ".." in Path(tarball_name).parts:
        raise PackError(f"Unsafe remote tarball name: {tarball_name!r}")

    candidate_mirrors = [active_mirror]
    if fallback_url and fallback_url != active_mirror:
        candidate_mirrors.append(fallback_url)

    with tempfile.TemporaryDirectory(prefix="olms-sp-sync-") as td:
        tarball_path = Path(td) / Path(tarball_name).name
        downloaded_from = None
        last_err: Optional[Exception] = None
        for m_url in candidate_mirrors:
            tb_url = urllib.parse.urljoin(m_url, tarball_name)
            try:
                tb_bytes = _fetch_bytes(tb_url, timeout=max(timeout, 15.0))
                tarball_path.write_bytes(tb_bytes)
                downloaded_from = tb_url
                break
            except (urllib.error.URLError, TimeoutError, OSError) as exc:
                last_err = exc
        if downloaded_from is None:
            raise PackError(f"Failed to download sponsor pack tarball from mirrors: {last_err}")

        install_res = install_pack(tarball_path, root=root, status_file=status_file)
        install_res["mirror"] = active_mirror
        install_res["downloaded_from"] = downloaded_from
        install_res["checked_mirrors"] = checked
        return install_res


def get_status(root: Path) -> Dict[str, Any]:
    current = root / "current"
    manifest = _read_installed_manifest(root)
    if manifest is None:
        return {
            "installed": False,
            "root": str(root),
            "current_path": str(current),
            "pack_version": None,
            "sponsors": [],
            "skins": [],
            "empty_slot_cta": None,
        }
    sponsors = manifest.get("sponsors") or []
    skins = [
        {
            "slug": s["slug"],
            "coord": s["coord"],
            "name": s["name"],
            "brand_label": (s.get("skin") or {}).get("brand_label", f"Skin powered by {s['name']}"),
            "raw_css": (s.get("skin") or {}).get("raw_css"),
        }
        for s in sponsors
        if (s.get("skin") or {}).get("raw_css")
    ]
    return {
        "installed": True,
        "root": str(root),
        "current_path": str(current),
        "target": os.readlink(current) if current.is_symlink() else None,
        "schema_version": manifest.get("schema_version"),
        "pack_version": manifest.get("pack_version"),
        "generated_at": manifest.get("generated_at"),
        "sponsor_count": len(sponsors),
        "sponsors": sponsors,
        "skins": skins,
        "empty_slot_cta": manifest.get("empty_slot_cta"),
    }


def _emit(payload: Dict[str, Any], as_json: bool) -> None:
    if as_json:
        print(json.dumps(payload, indent=2, ensure_ascii=False))
    else:
        for k, v in payload.items():
            if isinstance(v, (dict, list)):
                print(f"{k}: {len(v)} items" if isinstance(v, list) else f"{k}: ...")
            else:
                print(f"{k}: {v}")


def main() -> int:
    parser = argparse.ArgumentParser(description="OLMS offline Founding Angels sponsor pack manager")
    sub = parser.add_subparsers(dest="command", required=True)

    p_build = sub.add_parser("build", help="Build checksummed offline sponsor pack (and optional .tar.gz)")
    p_build.add_argument("--source", type=Path, help="Source dir containing slots/, skins/, NOTICE")
    p_build.add_argument("--out-dir", type=Path, required=True, help="Output pack directory")
    p_build.add_argument("--tarball", type=Path, help="Optional .tar.gz archive path")
    p_build.add_argument("--version", help="Explicit pack version label")
    p_build.add_argument("--fixture", action="store_true", help="Build from synthetic dummy sponsor fixture")
    p_build.add_argument("--json", action="store_true", help="Print JSON output")

    p_verify = sub.add_parser("verify", help="Verify manifest schema and all SHA-256 checksums")
    p_verify.add_argument("target", type=Path, help="Pack directory or .tar.gz archive")
    p_verify.add_argument("--json", action="store_true", help="Print JSON output")

    p_install = sub.add_parser("install", help="Verify and atomically install pack into current/ symlink")
    p_install.add_argument("source", type=Path, help="Pack directory or .tar.gz archive")
    p_install.add_argument("--root", type=Path, default=DEFAULT_ROOT)
    p_install.add_argument("--status-file", type=Path, default=DEFAULT_STATUS_FILE)
    p_install.add_argument("--allow-in-show-mode", action="store_true")
    p_install.add_argument("--if-missing-or-newer", action="store_true")
    p_install.add_argument("--json", action="store_true", help="Print JSON output")

    p_sync = sub.add_parser("sync", help="Offline-first dual-mirror sync (CONFIG MODE only)")
    p_sync.add_argument("--root", type=Path, default=DEFAULT_ROOT)
    p_sync.add_argument("--status-file", type=Path, default=DEFAULT_STATUS_FILE)
    p_sync.add_argument("--primary-url", default=DEFAULT_PRIMARY_MANIFEST_URL)
    p_sync.add_argument("--fallback-url", default=DEFAULT_FALLBACK_MANIFEST_URL)
    p_sync.add_argument("--check-only", action="store_true")
    p_sync.add_argument("--timeout", type=float, default=8.0)
    p_sync.add_argument("--json", action="store_true", help="Print JSON output")

    p_status = sub.add_parser("status", help="Show active installed sponsor pack status")
    p_status.add_argument("--root", type=Path, default=DEFAULT_ROOT)
    p_status.add_argument("--json", action="store_true", help="Print JSON output")

    args = parser.parse_args()
    try:
        if args.command == "build":
            if args.fixture:
                with tempfile.TemporaryDirectory(prefix="olms-fa-fixture-") as td:
                    src = Path(td)
                    populate_fixture_source(src)
                    res = build_pack(src, args.out_dir, tarball_path=args.tarball, explicit_version=args.version)
            else:
                if args.source is None:
                    raise PackError("Provide --source <dir> or --fixture")
                res = build_pack(args.source, args.out_dir, tarball_path=args.tarball, explicit_version=args.version)
            _emit(res, args.json)
        elif args.command == "verify":
            res = verify_source(args.target)
            _emit(res, args.json)
        elif args.command == "install":
            res = install_pack(
                args.source,
                root=args.root,
                status_file=args.status_file,
                allow_in_show_mode=args.allow_in_show_mode,
                if_missing_or_newer=args.if_missing_or_newer,
            )
            _emit(res, args.json)
        elif args.command == "sync":
            res = sync_pack(
                root=args.root,
                status_file=args.status_file,
                primary_url=args.primary_url,
                fallback_url=args.fallback_url,
                check_only=args.check_only,
                timeout=args.timeout,
            )
            _emit(res, args.json)
        elif args.command == "status":
            res = get_status(args.root)
            _emit(res, args.json)
        return 0
    except PackError as exc:
        if getattr(args, "json", False):
            print(json.dumps({"status": "error", "error": str(exc)}, indent=2))
        else:
            print(f"[OLMS SPONSOR-PACK ERROR] {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
