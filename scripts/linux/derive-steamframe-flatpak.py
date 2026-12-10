#!/usr/bin/env python3
"""Derive an aarch64 Steam Frame Flatpak manifest from scripts/linux/nuvio-flatpak.yml."""

import os
import re
import sys
import yaml


def resolve_app_root() -> str:
    env_root = os.environ.get("APP_ROOT")
    if env_root and os.path.isdir(env_root):
        return os.path.abspath(env_root)

    base = os.path.abspath("composeApp/build/compose/binaries/main-release/app")
    if os.path.isdir(base):
        nuvio_dir = os.path.join(base, "Nuvio")
        if os.path.isdir(nuvio_dir):
            return nuvio_dir
        subdirs = [
            os.path.join(base, d)
            for d in os.listdir(base)
            if os.path.isdir(os.path.join(base, d))
        ]
        if len(subdirs) == 1:
            return subdirs[0]
        return base

    raise FileNotFoundError(
        f"Could not find Compose distributable at {base}. Run :composeApp:createReleaseDistributable first."
    )


def substitute_vars(obj, replacements: dict):
    if isinstance(obj, str):
        for k, v in replacements.items():
            obj = obj.replace(k, v)
        return obj
    if isinstance(obj, list):
        return [substitute_vars(item, replacements) for item in obj]
    if isinstance(obj, dict):
        return {k: substitute_vars(v, replacements) for k, v in obj.items()}
    return obj


def main() -> None:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <input-manifest.yml> <output-manifest.yml>", file=sys.stderr)
        sys.exit(1)

    src_path, dst_path = sys.argv[1], sys.argv[2]
    with open(src_path, "r", encoding="utf-8") as f:
        manifest = yaml.safe_load(f)

    # 0. Substitute template placeholders such as ${app_root}
    app_root = resolve_app_root()
    manifest = substitute_vars(manifest, {"${app_root}": app_root})

    # 1. Drop x86-only VA-API extensions (not published for aarch64)
    add_exts = manifest.get("add-extensions")
    if isinstance(add_exts, dict):
        for key in list(add_exts.keys()):
            if "VAAPI" in key or "nvidia" in key.lower() or "intel" in key.lower():
                del add_exts[key]
        if not add_exts:
            del manifest["add-extensions"]

    # 2. Force V4L2 M2M copy-back hardware decode for Qualcomm Iris on Steam Frame
    #    and ensure /dev/video* (V4L2 decoder) and controllers are accessible in sandbox
    finish_args = manifest.setdefault("finish-args", [])
    finish_args = [a for a in finish_args if not str(a).startswith("--env=NUVIO_MPV_HWDEC=")]
    finish_args.append("--env=NUVIO_MPV_HWDEC=v4l2m2m-copy,auto-safe")
    if "--device=all" not in finish_args:
        finish_args.append("--device=all")
    manifest["finish-args"] = finish_args

    # 3. Disable CUDA and VDPAU when building libmpv (valid mpv meson options)
    def patch_modules(modules):
        if not isinstance(modules, list):
            return
        for mod in modules:
            if not isinstance(mod, dict):
                continue
            name = str(mod.get("name", "")).lower()
            if "mpv" in name or "libmpv" in name:
                opts = mod.get("config-opts", [])
                cleaned = [
                    o for o in opts
                    if not any(flag in str(o) for flag in ("cuda", "vdpau"))
                ]
                if mod.get("buildsystem") == "meson":
                    cleaned.extend([
                        "-Dcuda-hwaccel=disabled",
                        "-Dcuda-interop=disabled",
                        "-Dvdpau=disabled",
                    ])
                mod["config-opts"] = cleaned
            if "modules" in mod:
                patch_modules(mod["modules"])

    patch_modules(manifest.get("modules", []))

    dumped = yaml.safe_dump(manifest, sort_keys=False)
    remaining = sorted(set(re.findall(r"\$\{[A-Za-z0-9_]+\}", dumped)))
    if remaining:
        print(f"Warning: unresolved template placeholders remain: {remaining}", file=sys.stderr)

    with open(dst_path, "w", encoding="utf-8") as f:
        f.write(dumped)

    print(f"Wrote Steam Frame manifest to {dst_path} (app_root={app_root})")


if __name__ == "__main__":
    main()
