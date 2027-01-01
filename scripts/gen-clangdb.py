#!/usr/bin/env python3
"""把容器内的 Zephyr 编译数据库转成本机 clangd 可用的副本。

背景：M7 应用只能在容器里用 arm-none-eabi-gcc + Zephyr 编译，产物里的
`build/node/compile_commands.json` 指向 `/workspace/...` 与交叉 sysroot，本机 clangd
既看不到这些路径，也没有 arm-none-eabi 的 C 库。结果是对 Zephyr 源文件的诊断全是
"zephyr/kernel.h 找不到"，与代码无关。

本脚本只做四件事，不做编译：
  1. 把 `/workspace/<repo>`、`/workspace/cord-bsp` 换成本机路径；
  2. 编译器换成 clang + `--target=arm-none-eabi`，并补上 clang 自带头文件目录
     （Zephyr 用 -nostdinc，靠这份目录提供 stddef.h/stdint.h）；
  3. 去掉 `--sysroot=/usr/arm-none-eabi` 与交叉 gcc 的 -isystem（本机没有）；
  4. 写出 `build/compile_commands.json`，供仓库根的 `.clangd` 使用。

用法（先构建一次，让 build/node/compile_commands.json 存在）：

    docker exec -e ZEPHYR_BASE=/workspace/cord-bsp/source/zephyr \
        -e PATH=/workspace/cord-bsp/.venv/bin:$PATH <dev-container> \
        bash -lc 'cd /workspace/cord-firmware && FW_OUT=/workspace/cord-firmware/build make node'
    python3 scripts/gen-clangdb.py
"""
import argparse
import json
import pathlib
import subprocess
import sys

DROP_PREFIXES = ("--sysroot=/usr/arm-none-eabi", "-fno-asynchronous-unwind-tables")


def clang_resource_include() -> str:
    out = subprocess.run(["clang", "-print-resource-dir"], capture_output=True,
                         text=True, check=True).stdout.strip()
    return str(pathlib.Path(out) / "include")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=pathlib.Path, default=None,
                        help="容器产出的数据库（默认 build/node/compile_commands.json）")
    parser.add_argument("--output", type=pathlib.Path, default=None,
                        help="本机数据库（默认 build/compile_commands.json）")
    parser.add_argument("--bsp-prefix", type=pathlib.Path, default=None,
                        help="本机 cord-bsp 路径（默认 ../cord-bsp）")
    args = parser.parse_args()

    repo = pathlib.Path(__file__).resolve().parent.parent
    source = args.source or repo / "build" / "node" / "compile_commands.json"
    output = args.output or repo / "build" / "compile_commands.json"
    bsp = (args.bsp_prefix or (repo.parent / "cord-bsp")).resolve()
    if not source.is_file():
        print(f"missing {source}; build the app once in the container first", file=sys.stderr)
        return 2

    resource_include = clang_resource_include()
    try:
        entries = json.loads(source.read_text())
    except (OSError, json.JSONDecodeError) as error:
        print(f"cannot read {source}: {error}", file=sys.stderr)
        return 2

    def map_path(text: str) -> str:
        return (text.replace("/workspace/cord-firmware", str(repo))
                    .replace("/workspace/cord-bsp", str(bsp)))

    for entry in entries:
        tokens = map_path(entry["command"]).split()
        if tokens and tokens[0].endswith("arm-none-eabi-gcc"):
            tokens[0] = "clang"
            tokens[1:1] = ["--target=arm-none-eabi", "-isystem", resource_include]
        kept, index = [], 0
        while index < len(tokens):
            flag = tokens[index]
            if flag == "-isystem":
                following = tokens[index + 1] if index + 1 < len(tokens) else ""
                if "/usr/lib/gcc/arm-none-eabi" in following:
                    index += 2
                    continue
                kept.extend([flag, following])
                index += 2
                continue
            if flag.startswith(DROP_PREFIXES):
                index += 1
                continue
            kept.append(flag)
            index += 1
        entry["command"] = " ".join(kept)
        entry["directory"] = map_path(entry["directory"])
        entry.pop("output", None)

    output.write_text(json.dumps(entries, indent=1) + "\n")
    print(f"wrote {output} ({len(entries)} entries)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
