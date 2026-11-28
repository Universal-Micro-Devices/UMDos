# 发布拆分说明：UMDos public v2.6.112

> 本文件由 `tools/final_release.py` 生成。本目录是**最终发布快照**，不是开发快照。
> 源基线：`v2.6.112-dev.17`（`E:\OSworkdata\releases\v2.6.112-dev.17`，只读复制）。
> 完整规则、文档引用与目录对照见发布工作区的 `docs/release-split.md`（仓库根，不随快照复制）。

## 1. 版本

| 项 | 值 |
|---|---|
| 版本号 | `v2.6.112` |
| 类型 | `public` |
| 源基线 | `v2.6.112-dev.17` |
| 生成时间 | 2026-11-28T12:39:59+08:00 |
| 拆分工具 | `tools/final_release.py` 1.0 |

## 2. 目录归属

| 目录/文件 | 归属 | 说明 |
|---|---|---|
| `src/` | 共用（独立副本） | 完整内核/引导源码，含 `legacy/` 历史链 |
| `build.py` | 共用（独立副本） | 系统 ISO 构建；base 预检代码保留但不触发 |
| `fsgen.py` | 共用（独立副本） | 系统镜像认证；安装器会另行写入 `/config/auth` |
| `efi/` | 共用（源码） | Legacy + UEFI 混合 ISO 需要 |
| `user/` | 共用 | 内核内嵌用户态演示程序 |
| `docs/` | 共用 | 审计/路线图/启动链/修复记录 |
| `assets/logo/` | 共用 | 品牌 logo |
| `assets/icons/` | public 专属 | 安装向导占位图标与许可说明 |
| `installer/` | **public 专属** | 图形化安装引导源码 |
| `tools/build_installer.py` | **public 专属** | 构建 installer-only ISO |
| `tools/test_installer.py` | **public 专属** | 安装器回归 |
| `VERSION` | 版本专属 | `v2.6.112` |
| `README.md` | 版本专属 | 发布说明与构建记录 |

## 3. 与另一版本的差异

* 含 `installer/` 与 `tools/build_installer.py`；安装器为 Legacy BIOS 专用。
* 系统 ISO：`UMDos public v2.6.112.iso`（Legacy BIOS + UEFI 混合）。
* 安装器 ISO：`UMDos installer v2.6.112.iso`（仅 BIOS，独立镜像）。
* **已知差异**：当前实现尚未把安装向导合并进 public 系统 ISO 的启动菜单，
  因此 public 交付为“系统 ISO + 安装器 ISO”两个镜像。这是实现缺口，不是拆分
  规则允许的最终形态；正式发布前应决定合并方案或书面豁免。
* 未安装直接启动时，镜像沿用 dev 基线的默认认证；正式安装流程由安装器设置
  `user`（名称可改）与 `administrator` 密码，均写入 SHA3-256 + 盐。

## 4. 构建

```sh
python build.py
```

构建产物（系统镜像）：

* `UMDos v2.6.112.iso`
* `UMDos v2.6.112 floppy.img`
* `UMDos v2.6.112 hdd.img`

发布名（系统 ISO）：`UMDos public v2.6.112.iso`（与 `UMDos v2.6.112.iso` 字节相同）。

安装器 ISO（public）：`UMDos installer v2.6.112.iso`

## 5. 验证

```sh
python tools/verify_iso.py
python tools/verify_manifest.py
```

## 6. 源快照未被修改

拆分前后对源目录做了 SHA-256 全树比对：`328` 个文件，指纹 `a3438b90a6ac9686ff0fa0e4c47a8cb7f1512c6a9369a7d3e88f17c394edb2b9`，
拆分后一致。
