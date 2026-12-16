#!/usr/bin/env python3
"""把构建产物打成 LeviLauncher 可导入的 .levipack（zip）。

为什么不用 `cmake -E tar --format=zip`：它写 data descriptor（通用标志位
bit3 = 1），Android 的 ZipInputStream 处理不了，启动器会报「非法 ZIP 模组包」。
这里用 zipfile 显式写条目，保证 bit3 = 0。

包内布局：恰好一个顶层目录 `<mod-id>/`，直接含 manifest.json、.so 与 config/。
manifest 以仓库里的 manifest.json 为模板，构建时只覆盖 version。
"""

import argparse
import json
import os
import sys
import zipfile


def collect_files(root):
    result = []
    for current, dirs, files in os.walk(root):
        dirs.sort()
        files.sort()
        for name in files:
            full = os.path.join(current, name)
            rel = os.path.relpath(full, root).replace(os.sep, "/")
            result.append((full, rel))
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--mod-id", required=True)
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--library", required=True)
    parser.add_argument("--config-dir", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()

    with open(args.manifest, "r", encoding="utf-8") as handle:
        manifest = json.load(handle)
    manifest["version"] = args.version
    entry = manifest.get("entry", "")
    if not entry.endswith(".so"):
        print(f"错误：manifest.entry 不是 .so：{entry}", file=sys.stderr)
        return 1
    if not manifest.get("minecraft_versions"):
        print("错误：manifest.minecraft_versions 不能为空", file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    tmp = args.output + ".tmp"
    root = args.mod_id

    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        # 目录条目显式写入，保证解压端先建好顶层目录。
        archive.writestr(zipfile.ZipInfo(root + "/"), b"")
        archive.writestr(
            zipfile.ZipInfo(root + "/manifest.json"),
            (json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8"),
        )
        archive.write(args.library, root + "/" + entry)

        config_files = collect_files(args.config_dir)
        if config_files:
            archive.writestr(zipfile.ZipInfo(root + "/config/"), b"")
            for full, rel in config_files:
                archive.write(full, root + "/config/" + rel)

    # 校验：顶层只有一个目录、恰好一个 .so、manifest 与 entry 都在。
    with zipfile.ZipFile(tmp) as archive:
        names = archive.namelist()
        roots = {name.split("/", 1)[0] for name in names if name}
        so_entries = [name for name in names if name.endswith(".so")]
        if roots != {root}:
            print(f"错误：顶层目录不唯一：{sorted(roots)}", file=sys.stderr)
            os.remove(tmp)
            return 1
        if len(so_entries) != 1:
            print(f"错误：包内应恰好一个 .so，实际 {len(so_entries)} 个", file=sys.stderr)
            os.remove(tmp)
            return 1
        if f"{root}/manifest.json" not in names or f"{root}/{entry}" not in names:
            print("错误：包内缺少 manifest.json 或 entry 指向的 .so", file=sys.stderr)
            os.remove(tmp)
            return 1
        for info in archive.infolist():
            if info.flag_bits & 0x08:
                print(f"错误：条目 {info.filename} 使用了 data descriptor", file=sys.stderr)
                os.remove(tmp)
                return 1

    os.replace(tmp, args.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
