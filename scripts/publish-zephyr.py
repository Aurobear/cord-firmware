#!/usr/bin/env python3
"""发布一套完整的 Zephyr 产物，并生成 BSP 消费的发布清单。

发布集：zephyr.elf、zephyr.dts、zephyr.config、SHA256SUMS、manifest.json。
清单格式见 cord-bsp/docs/bsp/ipc/05-M7固件交付契约.md；本脚本只做描述，不决定
链接布局——布局由 apps/<app>/linker.ld 与所用作 Zephyr 板级配置决定。
"""
import ctypes
import hashlib
import os
import re
import shutil
import struct
import sys
import tempfile
from pathlib import Path

PT_LOAD = 1
PF_X = 0x1
PF_W = 0x2

# M7 视图的地址区间（与 U-Boot imx-regs.h 对齐）
TCML_START = 0x00000000
TCML_END = 0x00080000          # 512 KiB
DTCM_START = 0x20000000
DTCM_END = 0x20080000          # 512 KiB
DDR_START = 0x80000000


def fail(message):
    sys.exit(f'publish-zephyr: {message}')


def parse_load_regions(elf_path):
    """返回 (entry, [(name, vaddr, size, flags)])，只统计 PT_LOAD。"""
    data = elf_path.read_bytes()
    if data[:4] != b'\x7fELF':
        fail('Invalid Zephyr ELF header')
    if data[4] != 1 or data[5] != 1:
        fail('Only ELF32 little-endian is supported')
    entry = struct.unpack_from('<I', data, 0x18)[0]
    phoff = struct.unpack_from('<I', data, 0x1C)[0]
    phentsize = struct.unpack_from('<H', data, 0x2A)[0]
    phnum = struct.unpack_from('<H', data, 0x2C)[0]
    regions = []
    for index in range(phnum):
        base = phoff + index * phentsize
        p_type, _off, p_vaddr, _paddr, _filesz, p_memsz, p_flags, _align = \
            struct.unpack_from('<IIIIIIII', data, base)
        if p_type != PT_LOAD or p_memsz == 0:
            continue
        regions.append((p_vaddr, p_memsz, p_flags))
    if not regions:
        fail('ELF has no PT_LOAD segment')
    return entry, regions


def classify(vaddr):
    if TCML_START <= vaddr < TCML_END:
        return 'tcml'
    if DTCM_START <= vaddr < DTCM_END:
        return 'dtcm'
    if vaddr >= DDR_START:
        return 'ddr'
    return 'unknown'


def parse_rsc_table(dts_path):
    """从生成的 devicetree 里读出 chosen zephyr,ipc_rsc_table 的地址与大小。"""
    text = dts_path.read_text()
    chosen = re.search(r'zephyr,ipc_rsc_table\s*=\s*&(\w+)\s*;', text)
    if not chosen:
        return None, None
    label = chosen.group(1)
    node = re.search(rf'\b{label}:\s*\w+@([0-9a-fA-F]+)\s*\{{(.*?)\}};', text, re.S)
    if not node:
        return None, None
    addr = int(node.group(1), 16)
    reg = re.search(r'reg\s*=\s*<\s*(?:0x)?([0-9a-fA-F]+)\s+(?:0x)?([0-9a-fA-F]+)\s*>', node.group(2))
    if not reg:
        return addr, None
    return addr, int(reg.group(2), 16)


def build_manifest(elf_path, dts_path, extra_files):
    entry, raw = parse_load_regions(elf_path)
    rsc_addr, rsc_size = parse_rsc_table(dts_path)
    regions = []
    for vaddr, size, flags in sorted(raw):
        if rsc_addr is not None and vaddr == rsc_addr:
            name = 'rsc'
        elif flags & PF_X:
            name = 'text'
        elif flags & PF_W:
            name = 'data'
        else:
            name = 'rodata'
        space = classify(vaddr)
        if space == 'unknown':
            fail(f'PT_LOAD 0x{vaddr:08x} 不属于 tcml/dtcm/ddr，无法描述')
        regions.append({'name': name, 'vma': f'0x{vaddr:08x}',
                        'size': f'0x{size:x}', 'space': space})

    if not any(r['space'] == 'tcml' or r['space'] == 'dtcm' or r['space'] == 'ddr' for r in regions):
        fail('no loadable region classified')
    entry_space = next((r['space'] for r in regions
                        if int(r['vma'], 16) <= entry < int(r['vma'], 16) + int(r['size'], 16)), None)
    if entry_space is None:
        fail(f'entry 0x{entry:08x} 不在任何 PT_LOAD 段内')

    # 只有一个空间且各段首尾相接时，才能用单一镜像一次加载。
    spaces = {r['space'] for r in regions}
    contiguous = len(spaces) == 1
    if contiguous:
        ordered = sorted(regions, key=lambda r: int(r['vma'], 16))
        cursor = int(ordered[0]['vma'], 16)
        for region in ordered:
            if int(region['vma'], 16) != cursor:
                contiguous = False
                break
            cursor += int(region['size'], 16)

    manifest = {
        'schema': 1,
        'app': elf_path.parent.parent.name if elf_path.parent.name == 'zephyr' else 'unknown',
        'board': None,
        'zephyr_rev': None,
        'elf': 'zephyr.elf',
        'bin': 'zephyr.bin' if contiguous else None,
        'entry': f'0x{entry:08x}',
        'load_regions': regions,
        'rsc_table': f'0x{rsc_addr:08x}' if rsc_addr is not None else None,
        'rsc_table_size': f'0x{rsc_size:x}' if rsc_size else None,
        'sha256': {},
    }
    manifest['sha256'] = {name: hashlib.sha256(path.read_bytes()).hexdigest()
                          for name, path in extra_files.items()}
    return manifest, contiguous


def zephyr_revision(build_dir, config_path):
    """Zephyr 版本：优先 $ZEPHYR_BASE/VERSION，其次构建缓存里的 ZEPHYR_BASE。"""
    import subprocess
    candidates = []
    env_base = os.environ.get('ZEPHYR_BASE')
    if env_base:
        candidates.append(Path(env_base))
    cache = build_dir / 'CMakeCache.txt'
    if cache.is_file():
        for line in cache.read_text().splitlines():
            if line.startswith('ZEPHYR_BASE:'):
                candidates.append(Path(line.split('=', 1)[1]))
                break
    for base in candidates:
        version_file = base / 'VERSION'
        if not version_file.is_file():
            continue
        fields = {}
        for line in version_file.read_text().splitlines():
            if '=' in line:
                key, value = line.split('=', 1)
                fields[key.strip()] = value.strip()
        try:
            version = f"v{fields['VERSION_MAJOR']}.{fields['VERSION_MINOR']}.{fields['PATCHLEVEL']}"
        except KeyError:
            continue
        try:
            short = subprocess.check_output(
                ['git', '-C', str(base), 'rev-parse', '--short', 'HEAD'],
                text=True, stderr=subprocess.DEVNULL).strip()
            version = f'{version}+g{short}'
        except (OSError, subprocess.CalledProcessError):
            pass
        return version
    return None


def board_and_revision(build_dir, config_path):
    board, revision = None, None
    for line in config_path.read_text().splitlines():
        if line.startswith('CONFIG_BOARD_TARGET='):
            board = line.split('=', 1)[1].strip('"')
        elif line.startswith('CONFIG_ZEPHYR_VERSION='):
            revision = line.split('=', 1)[1].strip('"')
    return board, revision or zephyr_revision(build_dir, config_path)


def main(build, target):
    inputs = {'zephyr.elf': build / 'zephyr.elf', 'zephyr.dts': build / 'zephyr.dts',
              'zephyr.config': build / '.config'}
    for source in inputs.values():
        if not source.is_file() or not source.stat().st_size:
            fail(f'Missing or empty Zephyr artifact: {source}')
    if target.is_symlink() or (target.exists() and not target.is_dir()):
        fail('Zephyr artifact target must be a real directory')

    manifest, contiguous = build_manifest(inputs['zephyr.elf'], inputs['zephyr.dts'], inputs)
    board, revision = board_and_revision(build, inputs['zephyr.config'])
    manifest['board'] = board
    manifest['zephyr_rev'] = revision

    staged_bin = build / 'zephyr.bin'
    publish_bin = contiguous and staged_bin.is_file()
    if publish_bin:
        inputs['zephyr.bin'] = staged_bin
        manifest['sha256']['zephyr.bin'] = hashlib.sha256(staged_bin.read_bytes()).hexdigest()
    else:
        manifest['bin'] = None

    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.zephyr-publish-', dir=target.parent) as tmp:
        stage = Path(tmp)
        for name, source in inputs.items():
            shutil.copyfile(source, stage / name)
        sums = ''.join(f'{manifest["sha256"][name]}  {name}\n'
                       for name in sorted(manifest['sha256']))
        (stage / 'SHA256SUMS').write_text(sums)
        import json
        (stage / 'manifest.json').write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + '\n')
        if target.exists():
            exchange = ctypes.CDLL(None, use_errno=True).renameat2
            exchange.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]
            exchange.restype = ctypes.c_int
            if exchange(-100, os.fsencode(stage), -100, os.fsencode(target), 2):
                error = ctypes.get_errno()
                raise OSError(error, os.strerror(error))
        else:
            stage.rename(target)
    print(f'Published Zephyr ELF/DTS/config/SHA256SUMS/manifest.json: {target}')
    print(f'  entry={manifest["entry"]} bin={manifest["bin"]} regions={len(manifest["load_regions"])}')


if __name__ == '__main__':
    if len(sys.argv) != 3:
        fail('usage: publish-zephyr.py <build-dir> <target-dir>')
    main(Path(sys.argv[1]), Path(sys.argv[2]))
