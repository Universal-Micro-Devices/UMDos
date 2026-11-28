#!/usr/bin/env python3
"""构建可复现性辅助：把 pycdlib 生成 ISO 时用到的时间固定下来。

pycdlib 在写 ISO9660 卷描述符和目录记录时会直接调用 time.time() /
time.localtime()，默认取构建机的当前时间和本地时区。结果是：同一份源码
两次构建，ISO 里的卷创建/修改时间、目录记录时间都会不同，哈希自然也不同。

fixed_iso_time() 在构建 ISO 期间把 pycdlib 已导入子模块里的 time 引用换成
固定时间点（默认 2026-01-01 00:00:00 UTC），并把“本地时间”当作 UTC 处理，
从而消除构建时刻和时区的影响。需要别的固定时间点时，用环境变量
SOURCE_DATE_EPOCH（Unix 秒）覆盖即可。

注意：这里只影响构建脚本，不改变内核或认证逻辑。
"""
import contextlib
import os
import sys
import time

# 2026-01-01T00:00:00Z（固定构建时间戳，保证 ISO 字节稳定）
DEFAULT_SOURCE_DATE_EPOCH = 1767225600

_real_time = time


def source_date_epoch():
    """返回本次构建使用的固定时间点（Unix 秒）。优先 SOURCE_DATE_EPOCH。"""
    raw = os.environ.get("SOURCE_DATE_EPOCH")
    if raw:
        return int(raw)
    return DEFAULT_SOURCE_DATE_EPOCH


class _FixedTime:
    """time 模块的代理：只固定 time()/localtime()/gmtime()，其余原样转发。

    localtime() 返回 gmtime()，等价于强制把构建时区当作 UTC，这样同一份
    源码在不同时区的机器上也能得到相同的 ISO 字节。
    """

    def __init__(self, epoch):
        self._epoch = float(epoch)

    def time(self):
        return self._epoch

    def localtime(self, secs=None):
        return _real_time.gmtime(self._epoch if secs is None else secs)

    def gmtime(self, secs=None):
        return _real_time.gmtime(self._epoch if secs is None else secs)

    def __getattr__(self, name):
        return getattr(_real_time, name)


@contextlib.contextmanager
def fixed_iso_time(epoch=None):
    """在 with 块内固定 pycdlib 的构建时间（默认 2026-01-01 UTC）。

    替换所有已导入 pycdlib 子模块里的 time 引用，退出时恢复原样；如果
    pycdlib 内部实现变化导致核心模块没有可替换的 time，直接报错而不是
    悄悄产出不可复现的 ISO。
    """
    if epoch is None:
        epoch = source_date_epoch()
    # 确认核心子模块已导入（它们都直接持有 time 模块引用）。
    import pycdlib.dates
    import pycdlib.headervd
    import pycdlib.pycdlib

    shim = _FixedTime(epoch)
    patched = []
    for name, module in list(sys.modules.items()):
        if name != "pycdlib" and not name.startswith("pycdlib."):
            continue
        if getattr(module, "time", None) is _real_time:
            module.time = shim
            patched.append((name, module))
    patched_names = {name for name, _ in patched}
    required = {"pycdlib.dates", "pycdlib.headervd", "pycdlib.pycdlib"}
    if not required.issubset(patched_names):
        raise RuntimeError("pycdlib 时间戳补丁未生效（内部实现可能已变化）：已替换 %r"
                           % sorted(patched_names))
    try:
        yield epoch
    finally:
        for _, module in patched:
            module.time = _real_time
