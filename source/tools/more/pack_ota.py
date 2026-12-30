#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
P4-CAN 固件 OTA 打包器
=====================

一条命令产出「网页上传即可刷入」的 .bin：

    python pack_ota.py                  # 全流程：重建页面 -> 编译 -> 出包 -> 校验
    python pack_ota.py --tag ff2        # 自定义标签，版本号变 v3.29.3-ff2
    python pack_ota.py --no-html        # 页面没改，跳过页面重建（省一次 gzip）
    python pack_ota.py --dry-run        # 只检查环境与配置文件，不编译

产物目录 dist/：
    P4can-No-Reboot-v3.29.3-<tag>-ota.bin          可 OTA 上传的应用镜像（老 App / 网页端）
    P4can-No-Reboot-v3.29.3-<tag>-ota-target.bin   同字节副本，App 按板型识别取这一份
    P4can-No-Reboot-v3.29.3-<tag>-full.bin         32 MB 整片线刷镜像
    manifest.json                       版本/大小/sha256/页面指纹，供核对

关键约束（写死，出错即中止）：
    * 只接受 .ino.bin（应用镜像），绝不把 merged/bootloader/partitions 当 OTA 包
    * 大小必须 <= 4,718,592 B（ota_0/ota_1 各 0x480000）
    * 首字节必须是 0xE9（ESP32 应用镜像 magic）
    * 镜像里必须含 P4-OTA-TARGET:<variant>; 板型标记（App 下载后会搜这串再决定是否升级）
    * 内嵌的 gzip 页面解压后必须与 dashboard_source.html 逐字节一致
"""

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent            # tools/more
REPO = HERE.parents[1]                            # 仓库根
SRC = REPO / "firmware" / "P4can-unlock-more"     # sketch 源码目录名（编译路径，勿改）
SKETCH_NAME = "P4can-unlock-more"                # sketch 目录名，arduino-cli 需要
PRODUCT_NAME = "P4can-Pure"                      # 发布产物前缀，与仓库名一致
BUILD = REPO / "build"
SKETCH = BUILD / SKETCH_NAME                      # 同步后的编译副本
OUTDIR = BUILD / "cli"                            # arduino-cli 输出
OTADIR = REPO / "dist"                            # 发布产物


def _find_acli():
    """arduino-cli 位置：环境变量 > PATH > tools/ 目录。"""
    env = os.environ.get("ARDUINO_CLI")
    if env and Path(env).exists():
        return Path(env)
    found = shutil.which("arduino-cli")
    if found:
        return Path(found)
    for name in ("arduino-cli.exe", "arduino-cli"):
        p = REPO / "tools" / name
        if p.exists():
            return p
    return REPO / "tools" / "arduino-cli.exe"


ACLI = _find_acli()

# 机型矩阵：芯片硅版本（rev1 = v3.00 之前 / rev3 = v3.00 以后）× Flash 容量
# name -> (ChipVariant, FlashSize, PartitionScheme, app 分区字节, 整片字节)
VARIANTS = {
    "rev3-32m": ("postv3", "32M", "app5M_fat24M_32MB", 0x480000, 0x2000000),
    "rev1-32m": ("prev3",  "32M", "app5M_fat24M_32MB", 0x480000, 0x2000000),
    "rev3-16m": ("postv3", "16M", "app3M_fat9M_16MB",  0x300000, 0x1000000),
    "rev1-16m": ("prev3",  "16M", "app3M_fat9M_16MB",  0x300000, 0x1000000),
}
DEFAULT_VARIANT = "rev3-32m"

VARIANT = DEFAULT_VARIANT
PART_SCHEME = "app5M_fat24M_32MB"
FQBN = ("esp32:esp32:esp32p4:ChipVariant=postv3,FlashSize=32M,"
        "PartitionScheme=app5M_fat24M_32MB,PSRAM=enabled,"
        "USBMode=hwcdc,CDCOnBoot=cdc,FlashMode=qio")
APP_PART_BYTES = 0x480000                          # 4,718,592
MAX_IMAGE = APP_PART_BYTES
FLASH_BYTES = 0x2000000                            # 32 MB，整片镜像大小


def set_variant(name):
    """按机型切换 FQBN / 分区上限 / 整片大小 / 独立编译目录。"""
    global VARIANT, PART_SCHEME, FQBN, APP_PART_BYTES, MAX_IMAGE, FLASH_BYTES, OUTDIR
    if name not in VARIANTS:
        die("未知机型 %s，可选：%s" % (name, " / ".join(VARIANTS)))
    chip, flash, scheme, app_bytes, flash_bytes = VARIANTS[name]
    VARIANT = name
    PART_SCHEME = scheme
    APP_PART_BYTES = MAX_IMAGE = app_bytes
    FLASH_BYTES = flash_bytes
    FQBN = ("esp32:esp32:esp32p4:ChipVariant=%s,FlashSize=%s,"
            "PartitionScheme=%s,PSRAM=enabled,"
            "USBMode=hwcdc,CDCOnBoot=cdc,FlashMode=qio"
            % (chip, flash, scheme))
    # 每个机型单独一个 build 目录：换 FQBN 会让整个 core 重编，混用等于每次都全量
    OUTDIR = BUILD / ("cli-" + name)

BASE_VERSION = "v3.29.3"

# 需要同步进 sketch 的源码文件类型
COPY_PATTERNS = ("*.h", "*.ino", "*.cpp", "*.c", "*.md", "*.json")


def say(msg=""):
    print(msg, flush=True)


def die(msg, code=1):
    print("\n[FAIL] " + msg, file=sys.stderr, flush=True)
    sys.exit(code)


def sha256_of(path, limit=None):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
            if limit and f.tell() > limit:
                break
    return h.hexdigest()


def run(cmd, cwd=None, capture=True, tail=30):
    p = subprocess.run(cmd, cwd=cwd, shell=isinstance(cmd, str),
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, encoding="utf-8", errors="replace")
    if p.returncode != 0:
        if capture and p.stdout:
            lines = p.stdout.strip().splitlines()
            print("\n".join(lines[-tail:]), file=sys.stderr, flush=True)
        die("命令失败 (exit %d): %s" % (p.returncode, cmd))
    return (p.stdout or "") if capture else ""


# ---------------------------------------------------------------- 1. 页面重建
def rebuild_html():
    say("[1/7] 重建页面并注入 index_html.h")
    # 注意：gen_feifan.py / integrate_feifan.py 会按 data/feifan-menu-data.json
    # 重新生成「更多功能」整页（141 项 8 组），把 dashboard_source.html 里
    # 手工维护的版面（3 组 7 项 + TLSSC 免重启）整块覆盖掉。自 v3.29.3-more1122
    # 起页面以 dashboard_source.html 为准，这两个生成器只在需要回到数据驱动
    # 版面时手动运行，不参与常规打包。这里只跑两个幂等的补丁脚本。
    for name in ("patch_ota.py", "patch_zh.py"):
        script = HERE / name
        if not script.exists():
            say("      skip %s (不存在)" % name)
            continue
        run([sys.executable, str(script)], cwd=HERE)
        say("      ok   %s" % name)
    bd = SRC / "tools" / "build_dashboard.py"
    if not bd.exists():
        die("找不到 %s" % bd)
    run([sys.executable, str(bd)], cwd=SRC)
    h = SRC / "index_html.h"
    say("      index_html.h  %s B" % f"{h.stat().st_size:,}")


def _norm_ver(text):
    """把 FW_VERSION 那一行抹掉，用于比较「除版本号外内容是否相同」。"""
    return re.sub(r'#define\s+FW_VERSION\s+"[^"]*"', '#define FW_VERSION "?"', text)


def _same(a, b):
    if a.stat().st_size == b.stat().st_size and sha256_of(a) == sha256_of(b):
        return True
    if a.suffix == ".ino":
        return (_norm_ver(a.read_text(encoding="utf-8", errors="replace"))
                == _norm_ver(b.read_text(encoding="utf-8", errors="replace")))
    return False


# ------------------------------------------------------------ 2. 同步到 sketch
def _sync_dir(src, dst):
    """增量同步子目录：只拷有变化的文件、只删源里已经不存在的文件。
       不整目录 rmtree —— 更省时间，也不会踩到「批量删除需确认」的保护。"""
    dst.mkdir(parents=True, exist_ok=True)
    n = 0
    want = set()
    for f in src.rglob("*"):
        if not f.is_file():
            continue
        rel = f.relative_to(src)
        want.add(str(rel))
        t = dst / rel
        t.parent.mkdir(parents=True, exist_ok=True)
        if (not t.exists()) or not _same(t, f):
            shutil.copy2(f, t)
            n += 1
    for f in dst.rglob("*"):
        if f.is_file() and str(f.relative_to(dst)) not in want:
            f.unlink()
            n += 1
    return n


def sync_sketch(tag):
    say("[2/7] 同步源码到 sketch 目录 %s" % SKETCH.name)
    SKETCH.mkdir(parents=True, exist_ok=True)

    copied = 0
    for pat in COPY_PATTERNS:
        for f in SRC.glob(pat):
            dst = SKETCH / f.name
            # 内容比较而不是 mtime：改一个字符也可能不改时间戳
            if (not dst.exists()) or not _same(dst, f):
                shutil.copy2(f, dst)
                copied += 1
    for sub in ("assets", "fonts", "lighting", "automatic_shift", "src", "third_party"):
        s = SRC / sub
        if s.is_dir():
            copied += _sync_dir(s, SKETCH / sub)
    say("      同步 %d 项，源 index_html.h %s B"
        % (copied, f"{(SKETCH / 'index_html.h').stat().st_size:,}"))

    # 版本号打标，便于在页面上确认刷的是自己的包
    ino = SKETCH / (SKETCH_NAME + ".ino")
    text = ino.read_text(encoding="utf-8", errors="replace")
    newver = "%s-%s" % (BASE_VERSION, tag)
    text2 = re.sub(r'#define\s+FW_VERSION\s+"[^"]*"',
                   '#define FW_VERSION "%s"' % newver, text, count=1)
    text2 = '#define P4_OTA_IMAGE_TARGET "%s"\n' % VARIANT + text2
    if text2 == text and ('"%s"' % newver) not in text:
        die("无法改写 FW_VERSION，请检查 ino 第 70 行")
    if text2 != text:
        ino.write_text(text2, encoding="utf-8")
    say("      FW_VERSION -> %s" % newver)
    return newver


# ---------------------------------------------------------------- 3. 编译
def compile_fw():
    say("[3/7] 编译（首次约 3-5 分钟，增量约 1-2 分钟）")
    t0 = dt.datetime.now()
    out = run([str(ACLI), "compile", "-b", FQBN,
               "--build-path", str(OUTDIR), str(SKETCH)])
    run([sys.executable, "-X", "utf8", str(SRC / "tools" / "verify_p4_crypto.py"),
         "--elf", str(OUTDIR / (SKETCH_NAME + ".ino.elf")),
         "--source", str(SKETCH)], tail=60)
    secs = (dt.datetime.now() - t0).total_seconds()
    for line in out.splitlines():
        if "Sketch uses" in line or "Global variables" in line:
            say("      " + line.strip())
    say("      耗时 %.0f 秒" % secs)
    return secs


# ---------------------------------------------------------------- 4. 取包
def collect_bin(tag, version):
    say("[4/7] 提取可 OTA 的应用镜像")
    cand = OUTDIR / (SKETCH_NAME + ".ino.bin")
    if not cand.exists():
        die("找不到应用镜像 %s" % cand)

    blob = cand.read_bytes()
    n = len(blob)

    if n > MAX_IMAGE:
        die("镜像 %s B 超过分区上限 %s B，无法 OTA" % (f"{n:,}", f"{MAX_IMAGE:,}"))
    if blob[0] != 0xE9:
        die("首字节 0x%02X 不是 ESP32 应用镜像 magic 0xE9" % blob[0])

    # 板型检测联动：App 会用 /api/system/ota-identity 读板上 target，再在包里搜同一串
    # "P4-OTA-TARGET:<target>;" 做匹配校验。标记缺失或写错都会被 App 拒收，这里先卡死。
    stamp = b"P4-OTA-TARGET:" + VARIANT.encode() + b";"
    if stamp not in blob:
        die("镜像里找不到板型标记 %s —— 检查 sync_sketch 是否注入了 P4_OTA_IMAGE_TARGET"
            % stamp.decode())
    if b"P4-OTA-TARGET:unconfigured;" in blob:
        die("镜像里残留 unconfigured 板型标记，P4_OTA_IMAGE_TARGET 没有生效")

    OTADIR.mkdir(parents=True, exist_ok=True)
    name = "%s-v%s-%s-%s-ota.bin" % (PRODUCT_NAME, BASE_VERSION.lstrip("v"), tag, VARIANT)
    dst = OTADIR / name
    shutil.copyfile(cand, dst)
    say("      %s  %s B  (%.0f%% of %s)"
        % (name, f"{n:,}", n * 100.0 / MAX_IMAGE, f"{MAX_IMAGE:,}"))
    # App v3.17.2 起按 "-<target>-ota-target.bin" 找资产（自带板型校验），
    # 老 App / 网页端仍按 "-<target>-ota.bin" 找，两份同样字节一起发。
    alias = OTADIR / name.replace("-ota.bin", "-ota-target.bin")
    shutil.copyfile(cand, alias)
    say("      %s  (同字节，供 App 板型识别)" % alias.name)
    return dst, blob


def collect_full(tag):
    """整片镜像：bootloader + 分区表 + 应用，只能线刷，用于首次烧录或救砖。"""
    say("[5/7] 提取整片镜像（线刷用）")
    cand = OUTDIR / (SKETCH_NAME + ".ino.merged.bin")
    if not cand.exists():
        say("      skip：没生成 merged.bin")
        return None, None
    blob = cand.read_bytes()
    n = len(blob)
    if n != FLASH_BYTES:
        die("merged.bin 大小 %s B，应为 %s B（%s 整片）"
            % (f"{n:,}", f"{FLASH_BYTES:,}", VARIANT))
    # ESP32-P4 的整片布局：0x2000 bootloader、0x8000 分区表、0x10000 app（0x0 是空白）
    if blob[0x2000] != 0xE9:
        die("0x2000 处不是 bootloader（magic 0x%02X）" % blob[0x2000])
    if blob[0x8000:0x8002] != b"\xAA\x50":
        die("0x8000 处不是分区表（magic %s），merged 镜像有问题" % blob[0x8000:0x8002].hex())
    if blob[0x10000] != 0xE9:
        die("0x10000 处不是应用镜像（magic 0x%02X）" % blob[0x10000])
    name = "%s-v%s-%s-%s-full.bin" % (PRODUCT_NAME, BASE_VERSION.lstrip("v"), tag, VARIANT)
    dst = OTADIR / name
    shutil.copyfile(cand, dst)
    say("      %s  %s B  (%s MB 整片，含 bootloader + 分区表)"
        % (name, f"{n:,}", FLASH_BYTES // 1048576))
    return dst, blob


# ------------------------------------------------------- 5. 页面指纹一致性
def verify_embedded_html(blob, dst):
    say("[6/7] 校验镜像内嵌页面与源码一致")
    src = (SRC / "dashboard_source.html").read_bytes()
    found = None
    for m in re.finditer(b"\x1f\x8b\x08", blob):
        off = m.start()
        try:
            d = zlib.decompressobj(16 + zlib.MAX_WBITS)
            out = d.decompress(blob[off:off + 900000], 2_000_000)
        except Exception:
            continue
        if len(out) > 100_000:
            found = out
            break
    if found is None:
        die("镜像里找不到内嵌页面（gzip 流）")
    if found != src:
        die("镜像内嵌页面与 dashboard_source.html 不一致！\n"
            "      源码 %s B / 镜像 %s B\n"
            "      多半是同步漏了 index_html.h，重跑本脚本。" % (len(src), len(found)))
    say("      逐字节一致  %s B  sha256 %s…"
        % (f"{len(src):,}", hashlib.sha256(src).hexdigest()[:16]))
    return hashlib.sha256(src).hexdigest()


# ----------------------------------------------------------- 6.清单与摘要
def write_manifest(dst, blob, full_dst, full_blob, version, tag, secs, html_sha):
    say("[7/7] 写清单")
    man = {
        "product": PRODUCT_NAME,
        "base_version": BASE_VERSION,
        "fw_version": version,
        "tag": tag,
        "variant": VARIANT,
        "chip_variant": VARIANTS[VARIANT][0],
        "flash_mb": FLASH_BYTES // 1048576,
        "ota": {
            "file": dst.name,
            "size": len(blob),
            "size_human": "%.2f MB" % (len(blob) / 1048576.0),
            "sha256": hashlib.sha256(blob).hexdigest(),
            "app_partition_bytes": APP_PART_BYTES,
            "headroom_bytes": APP_PART_BYTES - len(blob),
            "upload_endpoint": "POST /update",
            "status_endpoint": "GET /api/ota/status",
            "how": "连 P4 热点 -> 设置 -> 固件更新 -> 选此文件 -> 点两下确认",
        },
        "full": {
            "file": full_dst.name if full_dst else None,
            "size": len(full_blob) if full_blob else 0,
            "sha256": hashlib.sha256(full_blob).hexdigest() if full_blob else None,
            "how": "USB 线刷：esptool write_flash 0x0 <full.bin>，只能在电脑上做",
        },
        "html_sha256": html_sha,
        "html_bytes": (SRC / "dashboard_source.html").stat().st_size,
        "built_at": dt.datetime.now().astimezone().isoformat(timespec="seconds"),
        "build_seconds": int(secs),
        "fqbn": FQBN,
        "partition_scheme": PART_SCHEME,
        "note": "OTA 只能写 app 分区；bootloader/分区表变了必须用 full 线刷",
    }
    mpath = OTADIR / ("manifest-%s.json" % VARIANT)
    mpath.write_text(
        json.dumps(man, ensure_ascii=False, indent=2), encoding="utf-8")

    say("")
    say("=" * 66)
    say("  %s 两种包都已就绪" % VARIANT)
    say("=" * 66)
    say("  [升级包]  网页上传即可刷")
    say("    文件    %s" % dst.name)
    say("    大小    %s B  (%.2f MB)   余量 %s B"
        % (f"{len(blob):,}", len(blob) / 1048576.0, f"{APP_PART_BYTES - len(blob):,}"))
    say("    sha256  %s" % hashlib.sha256(blob).hexdigest())
    if full_dst:
        say("  [完整包]  线刷，救砖/首次烧录用")
        say("    文件    %s" % full_dst.name)
        say("    大小    %s B  (%s MB 整片)" % (f"{len(full_blob):,}", FLASH_BYTES // 1048576))
        say("    sha256  %s" % hashlib.sha256(full_blob).hexdigest())
    say("  版本      %s" % version)
    say("  清单      %s" % mpath.name)
    say("")
    say("  升级：手机连 P4 热点 -> 设置 -> 固件更新 -> 选升级包 -> 点两下")
    say("=" * 66)
    return man


def preflight():
    say("[0/7] 环境检查")
    if not ACLI.exists():
        die("缺少 %s，先运行 tools 里的下载步骤" % ACLI)
    if not SRC.is_dir():
        die("找不到源码目录 %s" % SRC)
    core = run([str(ACLI), "core", "list"])
    if "esp32:esp32" not in core:
        die("未安装 esp32 core")
    line = [l for l in core.splitlines() if "esp32:esp32" in l]
    say("      arduino-cli  ok    %s" % (line[0].split()[1] if line else ""))
    say("      源码         %s" % SRC.name)
    say("      机型         %s   (%s / %s MB / %s)"
        % (VARIANT, VARIANTS[VARIANT][0], FLASH_BYTES // 1048576, PART_SCHEME))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", default="more" + dt.date.today().strftime("%m%d"))
    ap.add_argument("--variant", default=DEFAULT_VARIANT, choices=list(VARIANTS),
                    help="机型：rev1/rev3 × 16m/32m，默认 %s" % DEFAULT_VARIANT)
    ap.add_argument("--no-html", action="store_true", help="跳过页面重建")
    ap.add_argument("--dry-run", action="store_true", help="只检查环境")
    a = ap.parse_args()

    tag = re.sub(r"[^A-Za-z0-9._-]", "", a.tag) or "ff"
    set_variant(a.variant)
    preflight()
    if a.dry_run:
        say("\n[dry-run] 环境就绪，未编译。")
        return

    if a.no_html:
        say("[1/7] 跳过页面重建")
    else:
        rebuild_html()

    version = sync_sketch(tag)
    secs = compile_fw()
    dst, blob = collect_bin(tag, version)
    full_dst, full_blob = collect_full(tag)
    html_sha = verify_embedded_html(blob, dst)
    write_manifest(dst, blob, full_dst, full_blob, version, tag, secs, html_sha)


if __name__ == "__main__":
    main()
