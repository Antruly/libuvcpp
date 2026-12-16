#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""发布产物里**不许**出现任何 Oracle 二进制 —— 这是一条许可红线。

为什么要有这一条
----------------
Oracle Instant Client 的许可**不允许再分发**。本仓既不打包、也不附带、也不下载
它（`src/db/uvcpp_db_oracle.cpp` 只在运行时 `dlopen` 使用者自己装的那一份），所以
产物里出现 `libclntsh` 只可能是一件事：**谁在本机装了 Instant Client，又把构建
目录或系统路径里的某个文件顺手打进了包**。这类错误在 diff 里看不出来，在
`package_release.py` 的产物清单里也看不出来（它按白名单取文件），只在那份**打出来
的包**里。

所以判据在产物上，而且**往归档里面看**：`.zip` 的条目名、`.tar.*` 的成员路径、
`.deb` 的文件清单、`.rpm` 的文件清单。只看归档文件的**名字**是不够的 —— 一个
`uvcpp-x.y.z-linux-x64.zip` 里装着一个 `libclntsh.so.23.1`，名字上没有任何线索。

判据
----
  1. 每个入参（文件或目录，目录递归）逐个检查；
  2. 归档看里面：`.tar/.tar.gz/.tgz/.tar.xz/.tar.bz2`、`.zip`、`.deb`
     （`dpkg-deb -c`）、`.rpm`（`rpm -qlp`）。**另按内容嗅探**一遍
     gzip/xz/bzip2/zip 的魔数 —— 一个叫 `.msi`（本身就是 zip）的包被改名成
     别的后缀时，按扩展名会漏过去；
  3. 其余文件按**文件名**匹配（不区分大小写）这一组模式：
     `libclntsh*`、`libnnz*`、`oraociei*`、`oraons*`、`libsqora*`、`oci*.dll`、
     `oraocci*`、`libocijdbc*`；
  4. **不认识的格式一律失败**。这里的"格式"指**容器**：一个文件的内容看起来是
     归档（gzip/xz/bzip2/zip 魔数）却读不出成员清单，或者扩展名是已知的容器
     （`.msi`/`.7z`/`.cab`/`.dmg`/`.pkg`/`.iso`/`.rar`）而本脚本没有对应的读取
     办法 —— 一律红。这是"宁可红，不可放过"：读不出来等同于"里面可能有任意
     东西"。

退出码：0 全部干净；1 有命中或有不认识的容器格式；3 一个入参都没有（没判）。
失败行是 `FAIL <路径> <命中项>`，命中项带上它在归档里的完整成员路径。

用法
----
    python3 tests/tools/check_no_oracle_client.py dist/
    python3 tests/tools/check_no_oracle_client.py build-linux/ dist/*.zip

**fail closed**：`rpm` 包而本机没有 `rpm` 命令时退 1，不是跳过。
"""

import fnmatch
import os
import subprocess
import sys
import tarfile
import zipfile

# MSYS2 consoles may use cp1252 (or another local code page) on stdout/stderr;
# this script prints Chinese conclusions, so force UTF-8 output instead of
# failing with UnicodeEncodeError when the artifacts are clean.
for _stream in (sys.stdout, sys.stderr):
    _reconfigure = getattr(_stream, "reconfigure", None)
    if _reconfigure is not None:
        try:
            _reconfigure(encoding="utf-8", errors="replace")
        except ValueError:
            pass

# 命中即失败。按**文件名**（basename，不区分大小写）匹配。
ORACLE_PATTERNS = (
    "libclntsh*",
    "libnnz*",
    "oraociei*",
    "oraons*",
    "libsqora*",
    "oci*.dll",
    "oraocci*",
    "libocijdbc*",
)

TAR_EXTS = (".tar", ".tar.gz", ".tgz", ".tar.xz", ".txz", ".tar.bz2", ".tbz2")
ZIP_EXTS = (".zip", ".jar", ".nupkg")
DEB_EXTS = (".deb",)
RPM_EXTS = (".rpm",)
# 已知的容器格式，而本脚本没有读它们的办法 —— 见到就红。
UNREADABLE_CONTAINER_EXTS = (".msi", ".7z", ".cab", ".dmg", ".pkg", ".iso",
                             ".rar", ".jar", ".war", ".ear")

failures = 0


def fail(path, hit):
    global failures
    failures += 1
    print("FAIL %s %s" % (path, hit))


def ok(msg):
    print("OK " + msg)


def matches_oracle(name):
    """`name` 的 basename 命中 Oracle 二进制模式吗。"""
    base = name.replace("\\", "/").rsplit("/", 1)[-1].lower()
    return any(fnmatch.fnmatchcase(base, pat) for pat in ORACLE_PATTERNS)


def sniff_kind(path):
    """按魔数判断这是不是我们能列的归档。返回 "tar" / "zip" / None。

    为什么需要它：扩展名是**约定**，不是事实。`package_release.py` 打的是 zip，
    但"某个平台腿多打了一个 `.tar.gz` 而名字写成 `.bin`"这种错误，只有按内容
    嗅探才拦得住。而嗅探到归档却列不出成员，就是**不认识的格式** —— 红。
    """
    try:
        with open(path, "rb") as fh:
            head = fh.read(512)
    except OSError:
        return None
    if head[:4] == b"PK\x03\x04" or head[:4] == b"PK\x05\x06":
        return "zip"
    if head[:2] == b"\x1f\x8b":  # gzip
        return "tar"
    if head[:6] == b"\xfd7zXZ\x00":  # xz
        return "tar"
    if head[:3] == b"BZh":  # bzip2
        return "tar"
    if head[257:262] == b"ustar":
        return "tar"
    return None


def archive_members(path):
    """返回归档里的成员路径列表；读不出返回 `None`（调用方按"不认识"处理）。

    出错时打印 FAIL 并返回空列表 —— 读不出来等同于里面可能有任意东西。
    """
    low = path.lower()
    kind = None
    if low.endswith(TAR_EXTS):
        kind = "tar"
    elif low.endswith(ZIP_EXTS):
        kind = "zip"
    elif low.endswith(DEB_EXTS):
        kind = "deb"
    elif low.endswith(RPM_EXTS):
        kind = "rpm"
    else:
        kind = sniff_kind(path)

    if kind == "tar":
        try:
            with tarfile.open(path, "r:*") as tf:
                return [m.name for m in tf.getmembers()]
        except (tarfile.TarError, OSError) as e:
            fail(path, "读不出这个 tar 归档：%s" % e)
            return []
    if kind == "zip":
        try:
            with zipfile.ZipFile(path) as zf:
                return zf.namelist()
        except (zipfile.BadZipFile, OSError) as e:
            fail(path, "读不出这个 zip 归档：%s" % e)
            return []
    if kind == "deb":
        # `dpkg-deb -c` 的格式是 `-rw-r--r-- root/root 1234 2026-... ./usr/lib/x`，
        # 文件名在最后一列。没有 dpkg-deb 时退到 `ar` + `tar` 太啰嗦，直接失败。
        try:
            out = subprocess.run(["dpkg-deb", "-c", path],
                                 stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, check=True)
        except FileNotFoundError:
            fail(path, ".deb 需要 dpkg-deb，但本机没有 —— fail closed")
            return []
        except subprocess.CalledProcessError as e:
            fail(path, "dpkg-deb -c 失败：%s" %
                      e.stderr.decode("utf-8", "replace").strip())
            return []
        members = []
        for line in out.stdout.decode("utf-8", "replace").splitlines():
            parts = line.split()
            if len(parts) >= 6:
                members.append(parts[-1])
        return members
    if kind == "rpm":
        try:
            out = subprocess.run(["rpm", "-qlp", path],
                                 stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, check=True)
        except FileNotFoundError:
            fail(path, ".rpm 需要 rpm 命令，但本机没有 —— fail closed（这个包"
                      "里有什么，这次没看到）")
            return []
        except subprocess.CalledProcessError as e:
            fail(path, "rpm -qlp 失败：%s" %
                      e.stderr.decode("utf-8", "replace").strip())
            return []
        return out.stdout.decode("utf-8", "replace").splitlines()
    return None


def check_file(path):
    members = archive_members(path)
    if members is None:
        if path.lower().endswith(UNREADABLE_CONTAINER_EXTS):
            fail(path, "不认识的容器格式（读不出成员清单，宁可红不可放过）")
            return
        if matches_oracle(path):
            fail(path, os.path.basename(path))
        return
    for m in members:
        if matches_oracle(m):
            fail(path, m if m else "<空成员名>")


def main(argv):
    targets = [a for a in argv[1:] if a]
    if not targets:
        print("用法：check_no_oracle_client.py <文件或目录> [...]", file=sys.stderr)
        return 3

    checked = 0
    for t in targets:
        if os.path.isdir(t):
            for dirpath, _dirs, files in os.walk(t):
                for f in sorted(files):
                    check_file(os.path.join(dirpath, f))
                    checked += 1
        elif os.path.isfile(t):
            check_file(t)
            checked += 1
        else:
            fail(t, "路径不存在（产物没生成？）")

    if failures:
        print("FAIL：扫描了 %d 个产物，出现 Oracle 二进制或无法检查的容器"
              "（Instant Client 不可再分发）" % checked, file=sys.stderr)
        return 1
    ok("%d 个产物无 Oracle 二进制" % checked)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
