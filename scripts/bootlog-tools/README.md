# BootLog 工具脚本

## 文件清单

| 脚本 | 用途 | 运行位置 |
|---|---|---|
| `pull-bootlog.py` | 一键取日志+解码 | Windows/Mac 主机 |
| `read-sheng-log.py` | 日志解码器（sheng 现成） | Windows/Mac 主机 |

## 使用方法

### 一键取日志

```bash
# 1. 手动进 bootloader 模式（电源键+音量下）
# 2. 一键执行
python3 pull-bootlog.py
```

自动完成：`fastboot boot TWRP` → `adb dd` → `adb pull` → `read-sheng-log.py --decode`

### 手动解码

```bash
python3 read-sheng-log.py --decode bootlog.bin --out bootlog/
```

### 参数

| 参数 | 说明 |
|---|---|
| `--out DIR` | 输出目录（默认 `bootlog`） |
| `--no-reboot` | 跳过 fastboot boot（设备已在 TWRP） |
| `--twrp PATH` | TWRP 镜像路径 |
| `--decoder PATH` | 解码器路径 |

## 输出文件

| 文件 | 内容 |
|---|---|
| `header.txt` | `boot_id`、`rounds`、`state`（5=panic 落盘） |
| `msgbuf.txt` | 完整 kmsg 文本（含时间戳） |
| `latest.txt` | 最新消息 |

## Windows 兼容

`read-sheng-log.py` 已修复 Windows 兼容（`termios`/`tty` 条件导入）。

## 依赖

- Python 3.6+
- `adb` / `fastboot`（platform-tools）
- TWRP 镜像（`tools/twrp/RE0479boot/boot.img`）
