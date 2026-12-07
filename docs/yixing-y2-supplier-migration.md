# 义星 Y2 供应商原厂板迁移至 v1.0.23

本流程用于已核对实物板型的义星 Y2 2.4 英寸 4G/Wi-Fi 样板。2026-12-07 的样板出厂运行小智 2.5.3，芯片为 ESP32-S3 rev 0.2，配有 16 MiB Flash 和 8 MiB PSRAM。原应用槽各为 4.3125 MiB，目标应用为 6,434,064 字节。网页刷机在分区检查阶段停下，因为 v1.0.23 发布清单未收录这块样板的原厂分区指纹。

| 原分区 | 起始地址 | 大小 |
| --- | --- | --- |
| nvs | 0x9000 | 16 KiB |
| otadata | 0xD000 | 8 KiB |
| phy_init | 0xF000 | 4 KiB |
| ota_0 | 0x20000 | 4.3125 MiB |
| ota_1 | 0x470000 | 4.3125 MiB |
| assets | 0x8C0000 | 6.25 MiB |
| user_data | 0xF00000 | 1 MiB |

网页和工具均对地址 `0x8000` 起的 `0xC00` 字节计算 SHA-256。本样板为 `86e422d41a6d4e63ea3e41fcfda8832dd7d54ffe69b8101a4c263fca1ee6feff`。工具还检查原厂应用的项目名和 Y2 板型标识。其他指纹应先单独核对实物和分区用途。

## 准备并离线校验

以下命令在本仓库根目录的 macOS 终端运行。实测环境为 Homebrew esptool 5.7.0，使用它随附的 Python 及 cryptography。若尚未安装，先运行 `brew info esptool` 和 `brew install esptool`。

```sh
Y2_PYTHON="$(brew --prefix esptool)/libexec/bin/python"
Y2_RELEASE="$(mktemp -d)"
cp tools/yixing-y2-v1.0.23-release.json "$Y2_RELEASE/release.json"
for name in bootloader.bin partition-table.bin app.bin ota_data_initial.bin; do
  curl -fL --retry 2 "https://aistudio.gadgetlabs.cn/v1/firmware/yixing-y2/1.0.23/$name" \
    -o "$Y2_RELEASE/$name" || break
done
"$Y2_PYTHON" tools/migrate_yixing_y2.py check "$Y2_RELEASE"
```

仓库附带的是实测发布时取得的官方签名清单。工具使用仓库内置的 Ed25519 公钥验签，并检查板型、版本、写入地址、文件长度及 SHA-256。`check` 在 Mac 上运行，无需接板。已有原厂整片备份时，可加 `--factory-image /path/to/flash-read-1.bin` 检查源布局和原厂板型标识。

## 本地迁移

1. 用 USB 数据线连接目标板，关闭占用该串口的刷机页或串口监视器。运行 `"$Y2_PYTHON" -m serial.tools.list_ports -v`，核对该板的串口与 USB 序列号。样板使用原生 USB Serial/JTAG，序列号与芯片 MAC 一致。
2. 给备份选择仓库外的新目录，预留至少 32 MiB 空间。下方命令会替换引导程序、分区表与应用，初始化新 NVS 和 OTA 数据。原配置、资源和用户文件需从原厂整片备份找回。
3. 将下方端口和 MAC 替换为实物读数后执行。工具在同一次串口连接中核对 MAC、容量、安全状态和原分区。它独立读取两遍 Flash，分别写入新目录，回读文件并比较 SHA-256，然后才开始写板。

```sh
mkdir -p "$HOME/HardwareBackups/n5stack"
"$Y2_PYTHON" tools/migrate_yixing_y2.py migrate "$Y2_RELEASE" \
  --port /dev/cu.usbmodemXXXX --mac XX:XX:XX:XX:XX:XX \
  --backup-dir "$HOME/HardwareBackups/n5stack/y2-sample-01"
```

备份目录含两份 16 MiB 镜像和 `SHA256SUMS.txt`。请保存在本机。新分区布局见 [partitions.ota.csv](../partitions.ota.csv)。工具写入并校验五个区域：引导程序、分区表、24 KiB 新 NVS、首个 OTA 应用和 OTA 启动数据，然后复位。若在写入阶段中断，应保留两份备份并重新读取分区表判断现场状态；回到原厂系统需要恢复同一块板的整片镜像。该样板记录未做回刷演练。

## 2026-12-07 样板验收

本次实机使用迁移脚本的现场版本。两份原厂备份独立读取并逐字节相同，刷写前又复核了 SHA-256。五个写入区域均通过校验。启动日志显示应用来自 `0x10000`，串口 `info` 报告 `board=Yixing Y2`、`version=1.0.23`、`ota=true`。PCB 硬件修订号尚未确认。

| 项目 | 如何复测 | 该样板结果 |
| --- | --- | --- |
| 屏幕 | 查看文字、方向，串口运行 `screen-bench` | 现场显示正常。8 帧共 291,004 µs |
| 触控 | 用手点进页面并返回 | 通过。启动报告 `display-touch-ready / ESP_OK` |
| 电源键 | 短按灭屏，再短按亮屏 | 通过。此次验收覆盖短按 |
| 麦克风 | 串口运行 `mic-test`，比较安静与距板约 5 cm 说话时的多次结果 | 采样初始化成功，每次为 16 kHz、16,000 样本。现场两段说话期间峰值持续为 32,423，平均绝对幅度约 1,100，人声响应未通过 |

原厂启动日志与镜像初始化代码支持以下引脚映射。电源保持 GPIO18、按键 GPIO21、背光 GPIO12、共享复位 GPIO7；ST7789 屏幕的 MOSI/SCLK/CS/DC 为 8/9/10/11，模式 3、80 MHz；FT6336 的 SDA/SCL/INT 为 1/2/13；麦克风 BCLK/WS/DIN 为 5/3/4。上述映射与仓库 Y2 配置一致。麦克风的下一项诊断是分别比较两个 I²S 时隙的近讲响应；当前[采样代码](../main/es3c40p_audio.c)只取右时隙，此项原因尚待验证。
