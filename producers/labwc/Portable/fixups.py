#!/usr/bin/env python3
"""Post-install fixups for the portable Debian 13 labwc prefix.

The prefix keeps Debian 13's merged-usr layout and multiarch library
directory, adds flat entry points under usr/lib, rewrites every ELF RUNPATH to
$ORIGIN-relative entries, makes Vulkan/EGL vendor manifests relative and wraps
freshly installed executables so the bundle's Debian 13 dynamic loader is used
even when the prefix is relocated.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ELF_MAGIC = b"\x7fELF"

# glibc core objects are loaded by the bundled loader before any RUNPATH is
# consulted; leaving them untouched avoids fragile patchelf edits.
SKIP_RPATH_NAMES = {
    "ld-linux-aarch64.so.1",
    "libc.so.6",
    "libm.so.6",
    "libdl.so.2",
    "libpthread.so.0",
    "librt.so.1",
    "libresolv.so.2",
    "libutil.so.1",
    "libanl.so.1",
    "libBrokenLocale.so.1",
    "libmvec.so.1",
    "libthread_db.so.1",
}
SKIP_RPATH_PREFIXES = ("ld-linux", "libnss_", "python3")
# The build shell and the interpreter running fixups.py are live processes;
# patchelf cannot rewrite a mapped executable (ETXTBSY), and the bundle does
# not need to patch its own shell/interpreter anyway.
SKIP_RPATH_NAMES |= {"bash", "dash", "sh", "python3", "patchelf"}

WRAP_EXCLUDE = {
    "labwc",
    "labwc.bin",
    "anland-env",
    "startlabwc-anland",
    "sh",
    "dash",
    "bash",
    "busybox",
    "patchelf",
    "python3",
    "python3.13",
}


def run(cmd: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, text=True, capture_output=True)


def is_elf(path: Path) -> bool:
    try:
        with path.open("rb") as stream:
            return stream.read(4) == ELF_MAGIC
    except OSError:
        return False


def walk_elfs(roots: list[Path]):
    for root in roots:
        if not root.exists():
            continue
        for dirpath, _dirnames, filenames in os.walk(root):
            for name in filenames:
                path = Path(dirpath) / name
                if path.is_symlink() or not path.is_file():
                    continue
                if is_elf(path):
                    yield path


def needed_libs(path: Path) -> list[str]:
    result = run(["patchelf", "--print-needed", str(path)])
    if result.returncode != 0:
        return []
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


def interpreter(path: Path) -> str:
    result = run(["patchelf", "--print-interpreter", str(path)])
    return result.stdout.strip() if result.returncode == 0 else ""


def has_gresource(path: Path) -> bool:
    """Return True when the ELF has .gresource sections.

    patchelf relocates those sections and breaks GResource registration (seen
    with WirePlumber's Lua scripting module), so such objects are left
    untouched and resolved through the loader's --library-path instead.
    """
    try:
        with open(path, "rb") as handle:
            header = handle.read(64)
            if len(header) < 64 or header[:4] != b"\x7fELF":
                return False
            shoff = struct.unpack_from("<Q", header, 0x28)[0]
            shentsize = struct.unpack_from("<H", header, 0x3A)[0]
            shnum = struct.unpack_from("<H", header, 0x3C)[0]
            shstrndx = struct.unpack_from("<H", header, 0x3E)[0]
            if not shoff or not shnum or shstrndx >= shnum:
                return False
            handle.seek(shoff + shstrndx * shentsize)
            section = handle.read(shentsize)
            offset = struct.unpack_from("<Q", section, 0x18)[0]
            size = struct.unpack_from("<Q", section, 0x20)[0]
            handle.seek(offset)
            return b".gresource" in handle.read(size)
    except (OSError, struct.error):
        return False


def rpath_entries(directory: Path, usr: Path) -> list[str]:
    libdir = usr / "lib"
    multidir = usr / "lib" / "aarch64-linux-gnu"
    entries: list[str] = []
    if directory in {usr / "bin", usr / "sbin", usr / "libexec"}:
        entries.append("$ORIGIN/../lib")
    entries.append("$ORIGIN")
    for target in (libdir, multidir):
        rel = os.path.relpath(str(target), str(directory))
        entries.append("$ORIGIN" if rel == "." else f"$ORIGIN/{rel}")
    unique: list[str] = []
    for entry in entries:
        if entry not in unique:
            unique.append(entry)
    return ":".join(unique)


def cmd_flatten(args: argparse.Namespace) -> int:
    prefix = Path(args.prefix)
    usr = prefix / "usr"
    libdir = usr / "lib"
    multidir = libdir / "aarch64-linux-gnu"
    for name, target in (("bin", "usr/bin"), ("lib", "usr/lib"), ("sbin", "usr/sbin")):
        link = prefix / name
        if not link.exists() and not link.is_symlink():
            link.symlink_to(target)
            print(f"symlink {link} -> {target}")
    created = 0
    if multidir.is_dir():
        for entry in sorted(multidir.iterdir()):
            dest = libdir / entry.name
            if dest.exists() or dest.is_symlink():
                continue
            dest.symlink_to(Path("aarch64-linux-gnu") / entry.name)
            created += 1
    for directory in (
        "etc",
        "var",
        "var/cache",
        "var/lib",
        "var/log",
        "var/tmp",
        "run",
        "tmp",
        "usr/local",
        "usr/local/bin",
        "usr/local/lib",
        "usr/local/share",
    ):
        (prefix / directory).mkdir(parents=True, exist_ok=True)
    os.chmod(prefix / "tmp", 0o1777)
    print(f"flatten: created {created} flat usr/lib entry points")
    return 0


def cmd_rpath(args: argparse.Namespace) -> int:
    prefix = Path(args.prefix)
    usr = prefix / "usr"
    roots = [usr / "bin", usr / "sbin", usr / "lib", usr / "libexec", usr / "lib64"]
    patched = skipped = 0
    for path in walk_elfs(roots):
        name = path.name
        if name in SKIP_RPATH_NAMES or name.startswith(SKIP_RPATH_PREFIXES):
            skipped += 1
            continue
        if not needed_libs(path) and not interpreter(path):
            skipped += 1
            continue
        if has_gresource(path):
            skipped += 1
            continue
        rpath = rpath_entries(path.parent, usr)
        if os.environ.get("FIXUPS_DEBUG"):
            print(f"rpath: {path}", flush=True)
        if args.dry_run:
            print(f"{path}: {rpath}")
            patched += 1
            continue
        # Always patch a fresh copy and atomically replace the original.
        # Rewriting a library that is mapped by the build shell, python3 or a
        # patchelf child can corrupt live mappings or fail with ETXTBSY; the
        # mapped inode stays valid while the on-disk file is updated.
        temporary = path.with_name(path.name + ".anland-tmp")
        shutil.copy2(path, temporary)
        result = run(["patchelf", "--set-rpath", rpath, str(temporary)])
        if result.returncode != 0:
            temporary.unlink(missing_ok=True)
            print(f"rpath: patchelf failed for {path}: {result.stderr.strip()}", file=sys.stderr)
            return 1
        os.replace(temporary, path)
        patched += 1
    print(f"rpath: patched {patched}, skipped {skipped}")
    return 0


def _rewrite_library_paths(data, manifest: Path, prefix: Path) -> bool:
    changed = False
    if isinstance(data, dict):
        for key, value in data.items():
            if key == "library_path" and isinstance(value, str) and value.startswith("/"):
                target = prefix / value.lstrip("/")
                if target.exists() or target.is_symlink():
                    data[key] = os.path.relpath(str(target), str(manifest.parent))
                    changed = True
            elif _rewrite_library_paths(value, manifest, prefix):
                changed = True
    elif isinstance(data, list):
        for item in data:
            if _rewrite_library_paths(item, manifest, prefix):
                changed = True
    return changed


def cmd_icd(args: argparse.Namespace) -> int:
    prefix = Path(args.prefix)
    manifests = list((prefix / "usr/share/vulkan/icd.d").glob("*.json"))
    manifests += list((prefix / "usr/share/glvnd/egl_vendor.d").glob("*.json"))
    changed = 0
    for manifest in manifests:
        try:
            data = json.loads(manifest.read_text())
        except (OSError, json.JSONDecodeError) as error:
            print(f"icd: cannot parse {manifest}: {error}", file=sys.stderr)
            return 1
        if _rewrite_library_paths(data, manifest, prefix):
            manifest.write_text(json.dumps(data, indent=4) + "\n")
            changed += 1
    print(f"icd: rewrote {changed} manifest(s)")
    return 0


WRAPPER_TEMPLATE = """#!/bin/sh
# Generated by the Anland portable prefix build: run the real binary with the
# bundle's Debian 13 dynamic loader.  The real binary keeps its original
# basename under usr/libexec/labwc-portable/ so programs that derive config or
# identity from argv[0] (PipeWire, WirePlumber, ...) keep working; the wrapper
# and the real binary both resolve libraries through $ORIGIN RUNPATHs.
self=$0
case "$self" in
*/*) ;;
*) self=$(command -v -- "$self" 2>/dev/null || printf '%s' "$self") ;;
esac
dir=${self%/*}
[ "$dir" = "$self" ] && dir=.
real_dir=$(CDPATH= cd -P -- "$dir" 2>/dev/null && pwd -P) || real_dir=$dir
case "$real_dir" in
*/usr/bin|*/usr/sbin|*/usr/libexec) prefix=$(CDPATH= cd -- "$real_dir/../.." && pwd) ;;
*/bin|*/sbin) prefix=$(CDPATH= cd -- "$real_dir/.." && pwd) ;;
*) prefix=$(CDPATH= cd -- "$real_dir/../.." && pwd) ;;
esac
prefix=${prefix%/}
loader="$prefix/lib/ld-linux-aarch64.so.1"
real="$prefix/usr/libexec/labwc-portable/{name}"

# Bundle-relative lookup paths, so direct invocation (outside the launchers)
# still finds XKB, EGL/DRI, Vulkan and PipeWire/WirePlumber data.
: "${XKB_CONFIG_ROOT:=$prefix/usr/share/X11/xkb}"
: "${XDG_DATA_DIRS:=$prefix/usr/share:/usr/local/share:/usr/share}"
: "${XDG_CONFIG_DIRS:=$prefix/etc/xdg:/etc/xdg}"
: "${LIBGL_DRIVERS_PATH:=$prefix/usr/lib/dri}"
: "${GBM_BACKENDS_PATH:=$prefix/usr/lib/gbm}"
: "${__EGL_VENDOR_LIBRARY_DIRS:=$prefix/usr/share/glvnd/egl_vendor.d}"
: "${PIPEWIRE_CONFIG_DIR:=$prefix/usr/share/pipewire}"
: "${PIPEWIRE_MODULE_DIR:=$prefix/usr/lib/pipewire-0.3}"
: "${SPA_PLUGIN_DIR:=$prefix/usr/lib/spa-0.2}"
: "${WIREPLUMBER_CONFIG_DIR:=$prefix/usr/share/wireplumber}"
: "${WIREPLUMBER_MODULE_DIR:=$prefix/usr/lib/wireplumber-0.5}"
if [ -z "${VK_DRIVER_FILES:-}" ]; then
	for candidate in \
		"$prefix/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json" \
		"$prefix/usr/share/vulkan/icd.d/freedreno_icd.json"; do
		if [ -f "$candidate" ]; then
			VK_DRIVER_FILES="$candidate"
			break
		fi
	done
fi
export XKB_CONFIG_ROOT XDG_DATA_DIRS XDG_CONFIG_DIRS LIBGL_DRIVERS_PATH GBM_BACKENDS_PATH \
	__EGL_VENDOR_LIBRARY_DIRS PIPEWIRE_CONFIG_DIR PIPEWIRE_MODULE_DIR SPA_PLUGIN_DIR \
	WIREPLUMBER_CONFIG_DIR WIREPLUMBER_MODULE_DIR VK_DRIVER_FILES
# Use --library-path instead of exporting LD_LIBRARY_PATH: the bundle's glibc
# must not leak into host shell scripts, while unpatched GResource modules still
# resolve their DT_NEEDED libraries in relocated mode.
if [ -x "$loader" ]; then
	exec "$loader" --library-path \
		"$prefix/usr/lib:$prefix/usr/lib/aarch64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$real" "$@"
fi
exec "$real" "$@"
"""


def cmd_wrappers(args: argparse.Namespace) -> int:
    prefix = Path(args.prefix)
    usr = prefix / "usr"
    exclude = set(WRAP_EXCLUDE)
    try:
        exclude.add(Path(os.path.realpath(prefix / "bin" / "sh")).name)
    except OSError:
        pass
    real_dir = usr / "libexec" / "labwc-portable"
    real_dir.mkdir(parents=True, exist_ok=True)
    wrapped = 0
    for root in (usr / "bin", usr / "sbin"):
        if not root.is_dir():
            continue
        for path in sorted(root.iterdir()):
            if path.is_symlink() or not path.is_file():
                continue
            if path.name in exclude or path.name.endswith(".anland-real"):
                continue
            real = real_dir / path.name
            if real.exists():
                # Refresh an existing wrapper when the template changes.
                if not is_elf(path):
                    path.write_text(WRAPPER_TEMPLATE.replace("{name}", path.name))
                    path.chmod(0o755)
                continue
            if not (path.stat().st_mode & 0o111) or not is_elf(path):
                continue
            if not interpreter(path):
                continue
            path.rename(real)
            path.write_text(WRAPPER_TEMPLATE.replace("{name}", path.name))
            path.chmod(0o755)
            wrapped += 1

    # Symlinks to wrapped binaries (pipewire-pulse -> pipewire, pkill -> pgrep,
    # pw-play -> pw-cat, getty -> agetty, ...) also need a wrapper: the wrapper
    # runs a same-named symlink in real_dir, so argv[0] keeps the symlink's
    # basename (PipeWire selects pipewire-pulse.conf from it, pkill/pgrep
    # behaviour depends on it).  Absolute /etc/alternatives links are left to
    # the symlinks pass and resolve to the target wrapper.
    wrapped_names = {entry.name for entry in real_dir.iterdir()}
    for root in (usr / "bin", usr / "sbin"):
        if not root.is_dir():
            continue
        for path in sorted(root.iterdir()):
            if not path.is_symlink():
                continue
            target = os.readlink(path)
            if target.startswith("/"):
                continue
            target_name = Path(target).name
            if target_name not in wrapped_names:
                continue
            real = real_dir / path.name
            if not real.exists() and not real.is_symlink():
                real.symlink_to(target_name)
            path.unlink()
            path.write_text(WRAPPER_TEMPLATE.replace("{name}", path.name))
            path.chmod(0o755)
            wrapped += 1
    print(f"wrappers: wrapped {wrapped} executable(s)")
    return 0


def cmd_symlinks(args: argparse.Namespace) -> int:
    prefix = Path(args.prefix).resolve()
    skip_top = {"proc", "sys", "dev", "anland", "mesa", "work", "tmp", "root"}
    changed = 0
    for dirpath, dirnames, filenames in os.walk(prefix, followlinks=False):
        current = Path(dirpath)
        if current == prefix:
            dirnames[:] = [name for name in dirnames if name not in skip_top]
        for name in list(dirnames) + list(filenames):
            path = current / name
            if not path.is_symlink():
                continue
            target = os.readlink(path)
            if not target.startswith("/") or target.startswith("//"):
                continue
            candidate = prefix / target.lstrip("/")
            if not (candidate.exists() or candidate.is_symlink()):
                continue
            relative = os.path.relpath(candidate, path.parent)
            try:
                path.unlink()
                path.symlink_to(relative)
                changed += 1
            except OSError:
                continue
    print(f"symlinks: relocated {changed} absolute symlink(s)")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    prefix = Path(args.prefix)
    usr = prefix / "usr"
    libdir = usr / "lib"
    multidir = libdir / "aarch64-linux-gnu"
    errors: list[str] = []

    # Required layout.
    for name, target in (("bin", "usr/bin"), ("lib", "usr/lib")):
        link = prefix / name
        if not link.is_symlink() or os.readlink(link) != target:
            errors.append(f"{name} must be a symlink to {target}")
    for relative in (
        "usr/bin/labwc",
        "usr/bin/labwc.bin",
        "usr/bin/anland-env",
        "usr/bin/startlabwc-anland",
        "usr/bin/Xwayland",
        "usr/bin/foot",
        "usr/bin/fuzzel",
        "usr/bin/pipewire",
        "usr/bin/pipewire-pulse",
        "usr/bin/pkill",
        "usr/bin/wireplumber",
        "usr/bin/dbus-daemon",
        "usr/libexec/labwc-portable/Xwayland",
        "usr/libexec/labwc-portable/foot",
        "usr/libexec/labwc-portable/pipewire",
        "usr/libexec/labwc-portable/pipewire-pulse",
        "usr/libexec/labwc-portable/wireplumber",
        "usr/libexec/labwc-portable/dbus-daemon",
        "usr/lib/ld-linux-aarch64.so.1",
        "usr/share/X11/xkb/rules/evdev.xml",
        "usr/share/glvnd/egl_vendor.d/50_mesa.json",
    ):
        path = prefix / relative
        if not (path.exists() or path.is_symlink()):
            errors.append(f"missing required path: {relative}")
    if not any((libdir / "dri").glob("*_dri.so")):
        errors.append("no Mesa DRI drivers under usr/lib/dri")
    if not (libdir / "libvulkan_freedreno.so").exists():
        errors.append("missing usr/lib/libvulkan_freedreno.so flat entry")
    if not list((prefix / "usr/share/vulkan/icd.d").glob("*.json")):
        errors.append("no Vulkan ICD manifest")

    # Every DT_NEEDED of every bundled ELF must be provided inside the prefix.
    sonames: set[str] = set()
    for directory in (libdir, multidir):
        if directory.is_dir():
            for entry in directory.iterdir():
                sonames.add(entry.name)
            for dirpath, _dirnames, filenames in os.walk(directory):
                for name in filenames:
                    sonames.add(name)
    checked = 0
    for path in walk_elfs([usr / "bin", usr / "sbin", usr / "lib", usr / "libexec"]):
        checked += 1
        missing = [name for name in needed_libs(path) if name not in sonames]
        if missing:
            errors.append(f"{path.relative_to(prefix)}: missing {', '.join(missing)}")
        name = path.name
        if name in SKIP_RPATH_NAMES or name.startswith(SKIP_RPATH_PREFIXES):
            continue
        if has_gresource(path):
            continue
        if not needed_libs(path):
            continue
        result = run(["patchelf", "--print-rpath", str(path)])
        rpath = result.stdout.strip() if result.returncode == 0 else ""
        if "$ORIGIN" not in rpath:
            errors.append(f"{path.relative_to(prefix)}: non-$ORIGIN RUNPATH '{rpath}'")

    # Vendor manifests must be relocatable.
    for manifest in list((prefix / "usr/share/vulkan/icd.d").glob("*.json")) + list(
        (prefix / "usr/share/glvnd/egl_vendor.d").glob("*.json")
    ):
        try:
            data = json.loads(manifest.read_text())
        except (OSError, json.JSONDecodeError) as error:
            errors.append(f"{manifest.relative_to(prefix)}: unreadable: {error}")
            continue
        text = json.dumps(data)
        if '"library_path": "/' in text:
            errors.append(f"{manifest.relative_to(prefix)}: absolute library_path")

    if errors:
        for error in errors:
            print(f"verify: {error}", file=sys.stderr)
        print(f"verify: FAILED ({len(errors)} error(s))", file=sys.stderr)
        return 1
    print(f"verify: OK ({checked} ELF objects checked)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)
    for name in ("flatten", "rpath", "icd", "wrappers", "symlinks", "verify"):
        sub = subparsers.add_parser(name)
        sub.add_argument("--prefix", default="/")
        if name == "rpath":
            sub.add_argument("--dry-run", action="store_true")
        sub.set_defaults(func=globals()[f"cmd_{name}"])
    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
