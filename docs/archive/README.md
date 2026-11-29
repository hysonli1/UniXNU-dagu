# 归档文档

这里放**已被取代/仅作历史证据**的文档，只查证、不更新、不要再往里补内容。
**现状与进度以 `_work/` 为准**；根目录 `docs/` 只放当前仍有效的现状/事实参考。

| 文件 | 归档原因 | 现行替代 |
|---|---|---|
| `PROJECT-GUIDE.md` | 旧双主机（Mac VM `mymac` + Windows）时代的入门页，路径/环境全部失效 | `docs/PROJECT-GUIDE.md`（重写）、`_work/modules/env/` |
| `BUILD-GUIDE.md` | 旧 333 行编译指南，已被 2026-11-21 的完整构建指南取代 | `docs/BUILD-GUIDE.md`（现为完整版） |
| `CONFIGURATION.md` | 2026-11-18 的配置快照，之后 board.toml/补丁/脚本多次变化 | `board.toml`（唯一权威）、`_work/modules/*/notes.md` |
| `PORTING-LOG.md` | 早期 bring-up 流水（环境为旧 Mac 工作区），过程已被后续里程碑覆盖 | `_work/modules/{kernel,uefi,storage}/notes.md`、`docs/archive/MILESTONE-*.md` |
| `MIGRATION.md` | 2026-11-17「14 个设备文件从官方仓搬回」的迁移记录 | `_work/knowledge/repo-placement.md` §1 |
| `MILESTONE-2026-11-14-MENU.md` | 菜单里程碑（含当时主机排错 12 条） | `_work/modules/uefi/notes.md` |
| `MILESTONE-2026-11-16-UFS-DUALBOOT.md` | UFS 打通 + 双系统切分里程碑（含 F2FS 缩容教训） | `_work/modules/storage/`、`_work/modules/dualsys/notes.md` |
| `GPU-STATUS.md` | GPU 逐轮实验日志（v 系列镜像），已被 2026-11-25 冻结归档取代 | `docs/gpu-re/00-STATUS.md`（入口）→ `05-FINDINGS` |
| `GPU-KERNEL-NOTES.md` | GPU 内核侧调研（含「桌面走 CPU 合成」的论证） | `docs/gpu-re/`、`_work/modules/gpu/notes.md` |
| `DISPLAY-PORT-NOTES.md` | 显示移植 §1–26 逐轮反汇编证据（1538 行） | `docs/DISPLAY-STATUS.md`、`_work/modules/display/notes.md` |
| `UFS-DEBUG-SUMMARY.md` | UFS 调试流水 | `docs/UFS-INVENTORY.md`、`_work/modules/storage/notes.md` |
| `GPU-BRINGUP-CHECKPOINT-20261120.md` | 2026-11-20 中途检查点，结论被后续实测推翻/推进 | `docs/gpu-re/05-FINDINGS-20261124.md` |

归档日期：2026-11-30（上一批：2026-11-24）。
说明：这里的行号引用仍然有效（文件未改内容），只是路径变成了 `docs/archive/<name>.md`。
