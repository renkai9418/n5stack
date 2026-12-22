# N5Stack 固件

N5Stack 是基于 ESP32-S3 的声递（Relay）设备固件，支持 ES3C40P 和义星 Y2。设备可通过一次性配对码连接工作站，查看授权会话、使用语音草稿，并在确认后把文字发送给 Codex。ES3C40P 可将语音速记保存到 microSD 卡并离线查看。

已联网的设备可以在「设置 → 关于与更新」检查 OTA。首次安装或恢复可使用 [网页刷机](https://aistudio.gadgetlabs.cn/firmware)，工作站客户端在 [下载页](https://aistudio.gadgetlabs.cn/downloads)。

## 编译和烧录

使用 ESP-IDF v5.5.2。进入此目录并加载 ESP-IDF 环境后，按板子的 USB 连接方式选配置：

```sh
# ESP32-S3 原生 USB Serial/JTAG
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash

# CP210x、CH34x 等 USB 转 UART 口，使用独立编译目录
idf.py -B build-uart -D SDKCONFIG="$PWD/build-uart/sdkconfig" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.uart" build
idf.py -B build-uart -D SDKCONFIG="$PWD/build-uart/sdkconfig" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.uart" -p /dev/cu.usbserialXXXX flash
```

上述默认配置按 4 MB Flash 构建。对于经探测确认的 16 MB 原生 USB 开发板，使用同一个编译目录和参数构建、烧录：

```sh
idf.py -B build-s3-16mb -D SDKCONFIG="$PWD/build-s3-16mb/sdkconfig" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.s3-16mb" build
idf.py -B build-s3-16mb -D SDKCONFIG="$PWD/build-s3-16mb/sdkconfig" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.s3-16mb" -p /dev/cu.usbmodemXXXX flash
```

烧录前核对芯片和 Flash 容量。实际串口名取 `ls /dev/cu.*` 新出现的一项。

两块屏幕板的非 OTA 开发版使用 [7 MiB 单应用分区表](partitions.display.csv)。首次切换请使用下面的新构建目录，避免复用旧的 6 MiB 配置。改变分区布局前先备份，烧录时需包含分区表。已启用 OTA 的设备请按[固件发布与升级](#固件发布与升级)构建和升级。

## ES3C40P 屏幕板

板厂资料标注 ST7796S SPI 屏（320×480）、FT6336U I²C 触控和 ES8311 I²S 音频。用专用配置启用板载屏幕、触控、麦克风和 8 MB PSRAM。[板厂参数与引脚表](https://www.lcdwiki.com/zh/4.0inch_ESP32-S3_Display)

```sh
idf.py -B build-es3c40p-dev -D SDKCONFIG="$PWD/build-es3c40p-dev/sdkconfig" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.s3-16mb;sdkconfig.es3c40p" build
idf.py -B build-es3c40p-dev -D SDKCONFIG="$PWD/build-es3c40p-dev/sdkconfig" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.s3-16mb;sdkconfig.es3c40p" -p /dev/cu.usbmodemXXXX flash
```

在 ES3C40P 和义星 Y2 上，点 **Agent Link** 右侧的刷新图标，可更新 Agent 用量和已同步会话。图标在请求期间旋转。即使数据没有变化，成功后也会提示「已更新」。失败时会提示原因。自动同步成功时不弹提示。

点会话查看近期历史，点 **Stop** 请求取消任务。用配对码绑定后，按住 **Hold to talk** 录音，设备同时通过 Wi-Fi 把音频发给 Studio 转写。转写出现在可滚动的草稿区域，点 **Send** 才进入 Codex 会话，也可以点 **Discard**。串口 `mic-test` 命令读取 1 秒并报告采样数和幅度，不转写或提交。

会话显示「被占用」时，可以查看历史、录制或重录草稿。Codex 切换页面后可能仍在后台保留写入权。保持屏幕亮起并停留在详情页，设备会在 3 秒后复查，仍被占用时逐步延长间隔，最长 30 秒。也可以点「重新检查会话」立即复查。恢复后需手动确认发送。工作站明确标为只读的会话不会自动重试。

工作站重启后，旧的会话写入凭据可能失效。设备会保留草稿并重新检查会话，恢复后需要再次确认发送。若点「停止」时任务已经结束，设备会提示「任务已结束」。

Agent Link 的普通追问可以点选或输入文字。语音回答先填入输入框，点「提交回答」才发出。Relay 0.1.6 的命令和文件审批仅支持可识别的一次性审批选项组合。点「批准一次」后再次核对详情，点「确认批准」才提交。确认页的「取消」仅关闭确认页，审批列表的「拒绝」和「取消请求」会回复工作站。遇到未知选项或额外权限，请回工作站处理。

提交前设备会重读会话，核对会话、当前任务、写入凭据和完整请求。请求变化后必须重新检查。审批和追问的接口没有可查询的发送回执，结果不明时只刷新会话，请在工作站核对。设备在内存中记住最近 8 个已接受或回执不明的请求，重启后清除。

Agent Link 转写遇到临时连接故障时会重新连接一次，从本次录音的第一帧重新上传。服务繁忙时会稍后再试，每次录音总共最多重试两次。转写成功后仍须确认发送。若提示绑定工作站，请检查配对和语音授权。

点「重录」后可以点「取消」返回原草稿。只有收到有效的新文字才会替换原稿。转写失败、内容为空或超过长度上限时，原稿仍可查看。

### Wi-Fi 联调

已绑定的 ES3C40P 可以复用原来的 Wi-Fi、HTTPS 证书和设备令牌连接轻量 Codex 工作站。以下为旧版 Orca 工作站的局域网联调流程。日常使用可直接走下文的公网配对。

轻量工作站支持新版设备首页。开机联网后会自动显示工作台，读取 Codex 的真实账号配额和已授权会话状态。固件采用 14 px 中文字库和紧凑的会话布局。普通选项在会话底部显示，命令与文件审批在 Mac 管理页处理。

在 Mac 工作站新建 Codex 会话，或勾选已有会话的「同步到设备」。设备首页会自动更新已授权会话列表。切换首页和会话时先显示设备本地页面，工作站数据随后刷新。

ES3C40P 支持 2.4 GHz Wi-Fi。开发板和 Mac 连到同一个、允许设备互访的网络。给 Orca 工作站配置加上：

```json
"lan": {
  "address": "192.168.0.20",
  "port": 16773,
  "certFile": "/absolute/path/workstation.pem",
  "keyFile": "/absolute/path/workstation-key.pem"
}
```

把地址换成 Mac 的实际局域网地址。证书可以用本地 OpenSSL 生成，名称为 `mageai-workstation`，SAN 含这个名称和 Mac 地址。私钥和工作站配置应放在仓库之外。

```sh
umask 077
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -sha256 -days 825 \
  -subj '/CN=mageai-workstation' \
  -addext 'subjectAltName=DNS:mageai-workstation,IP:192.168.0.20' \
  -addext 'basicConstraints=critical,CA:TRUE' \
  -addext 'keyUsage=critical,digitalSignature,keyCertSign' \
  -addext 'extendedKeyUsage=serverAuth' \
  -out workstation.pem -keyout workstation-key.pem
```

用上述配置启动 Orca，确认工作站日志里有 `Device HTTPS listening`。关闭占用开发板串口的 USB 桥，在 ESP-IDF 环境下运行 `python tools/provision_wifi.py /dev/cu.usbmodemXXXX /absolute/path/workstation.json`。打开它输出的本机页面，填 Wi-Fi 名称和密码。页面只监听 Mac 的回环接口，配置写到开发板的 NVS 后会关闭。设备把这次写入的证书作为 HTTPS 信任锚，局域网接口仍要求设备令牌。

屏幕显示 **Wi-Fi ready** 后，USB 数据桥不再参与。用充电宝或 USB 电源独立供电，进入 **Agent Link**、选会话、按住 **Hold to talk** 说话。转写进入草稿，点 **Send** 后才提交。设备通过 Wi-Fi 刷新回复。连接断开会自动重连，发送状态不明时可重新进入原会话核对。Mac 保持运行，当前只支持同一局域网。Mac 地址或证书变化时，更新工作站配置再通过 USB 重新配网。串口 `wifi-reset` 清除配网并回到 USB 模式。

#### 用手机配置或修改 Wi-Fi

首次开机进入桌面。打开「设置 → Wi-Fi」，选择「在设备上连接」直接输入密码，或点「用手机重新配网」打开临时热点。用手机相机扫屏幕上的二维码加入 `Relay-xxxx`，也可以手动输入屏幕上的临时密码。配网热点用 WPA2 保护网页提交的网络密码。成功后、点 **Cancel** 或开启 5 分钟未完成时，配网热点关闭。系统可能自动弹出配网页，没弹时用浏览器打开 `http://192.168.4.1`。

设备的 Wi-Fi 设置页列出最近保存的 3 个网络名称。在设备上重新连接已保存的加密网络时，密码留空可使用原密码，输入新密码可改用新密码。

用手机扫码后，选择继续连接没有互联网的设备热点。若未自动弹出配网页，在系统浏览器中打开 `http://192.168.4.1/`。手机配网页列出开发板扫描到的附近 2.4 GHz 网络，也可手填 SSID。设备拿到新网络的 IP 后才保存。密码有误或热点未打开时可以重试，退出配网会恢复原网络。配网页只修改 Wi-Fi 凭据，工作站绑定保留。未绑定工作站的新设备仍需要完成一次工作站绑定。

「已保存网络」列出设备最近成功连接的三个网络。再次使用时选名称即可，页面不会显示保存的密码。热点密码换了就用手填表单重新连接一次。`wifi-reset` 同时清除已保存的网络和工作站绑定。

另一台手机已开启的 2.4 GHz 热点可以点「重新扫描」并从列表直接选择。若用提供热点的同一台手机配网，点「用这台手机开热点」并填写名称和密码，提交后退出声递配网热点，再打开个人热点并开启「最大兼容性」。开发板会尝试连接最多 60 秒。板子换网络后，当前局域网版仍要求 Mac 在同一网络，且已绑定的 Mac 地址可达。

#### 通过公网中继连接工作站

新版 ES3C40P 和义星 Y2 可通过设备码绑定电脑。两端各自能上网后，在设备上点「设置 → 绑定工作站 → 显示配对码」，并在电脑客户端的「设备」页输入屏幕上的 8 位码。设备可以连手机热点，电脑可以连其他网络。设备保存绑定后会自动重启，再通过加密中继连接电脑。

在联调环境也可以导入工作站导出的中继配对文件。用 USB 把配对文件写到板子，再给板子选一个能上网的 Wi-Fi 或 2.4 GHz 手机热点。

```sh
python tools/provision_relay.py /dev/cu.usbmodemXXXX /private/path/device-pairing.json
```

配对文件中的可选字段 `voiceToken` 必须为 64 位小写十六进制字符串。导入旧格式文件会替换原绑定并清除其语音令牌。若未单独配置 Studio 令牌，需重新在线配对或另行配置语音服务。

配置后，设备先通过 HTTPS 查询中继位置，再在 WebSocket 上校验配对时保存的工作站公钥。会话请求和回复通过端到端加密传输，录音通过 HTTPS 直达 Studio。串口 `info` 可查看 Wi-Fi IP 及中继连接状态。要恢复局域网连接，使用同一个工具加 `--clear` 移除中继配对，然后让板子与 Mac 连到同一网络。

设备在按住按钮期间逐帧编码 16 kHz 单声道 Opus，并通过 HTTPS 上传到 Studio。松手后设备发送结束标记，Studio 识别并返回草稿。

真机使用手机热点、Mac 使用原 Wi-Fi 时，已通过公网中继验证会话读取、文字发送、显示回复和停止任务。新版 Opus 链路也通过了真人录音测试，设备正确显示草稿，用户确认后收到 Codex 回复。

### 中文字库

屏幕文字使用从 [Noto Sans CJK SC 2.004](https://github.com/notofonts/noto-cjk/releases/tag/Sans2.004) 生成的 11、14 和 17 px 字库，覆盖基本汉字、扩展 A 和常用标点。会话名称、历史和转写草稿共用字库。字体许可证见 [SIL OFL 1.1](main/fonts/NotoSansCJK-OFL.txt)。源字体版权为 © 2014–2021 Adobe。

需要重生成时，下载该版本的 `NotoSansCJKsc-Regular.otf`，运行 `tools/build_cjk_font.sh /path/to/NotoSansCJKsc-Regular.otf`。官方 OTA 配置为每个应用槽保留 7 MiB。旧分区迁移可在网页刷机时备份后操作。

## 义星 Y2 屏幕板

供应商小智原厂板首次迁移至 v1.0.23，可参考[本地迁移步骤与实机验收记录](docs/yixing-y2-supplier-migration.md)。

义星 Y2 使用 ST7789 240 × 320 屏幕、FT6336 触控和数字 I²S 麦克风。使用 ESP-IDF v5.5.2 在仓库根目录单独构建。把示例中的 `COM3` 换成这块 Y2 实际的 USB 串口。

```powershell
$defaults = 'sdkconfig.defaults;sdkconfig.s3-16mb;sdkconfig.es3c40p;sdkconfig.yixing-y2'
idf.py -B build-yixing-y2-dev -D "SDKCONFIG=$PWD/build-yixing-y2-dev/sdkconfig" -D "SDKCONFIG_DEFAULTS=$defaults" build
idf.py -B build-yixing-y2-dev -D "SDKCONFIG=$PWD/build-yixing-y2-dev/sdkconfig" -D "SDKCONFIG_DEFAULTS=$defaults" -p COM3 flash
```

Y2 启动时会保持电池供电。短按电源键切换屏幕，长按约 2 秒释放电源自锁。串口 `info` 显示 `Yixing Y2`，`mic-test` 可检查一秒录音的采样数和幅度。`python tools/screen_snapshot.py COM3 y2.png` 可抓取 240 × 320 的界面。

### 仅供本地联调的 Y2 速记

单独使用测试构建目录，在上述构建命令中加 `-D MAGEAI_USB_NOTE_QA=ON`。只支持使用原生 USB Serial/JTAG 的 Y2。默认构建关闭此入口，请勿用测试目录打发布包。

在可信电脑上启动只监听回环地址的 Studio 语音服务，运行 `python tools/usb_note_qa.py COM3 --port 16884`。保留原有 Wi-Fi 和绑定，等待「语音速记」显示「USB 本地转写」再手动新录一份。脚本只向本机发送这一份的 Opus 分段，结束即退出。未出现提示或提示已消失时，请勿录制本地测试内容，普通速记仍会使用原 Studio。

桥接脚本最多等 9 分钟，设备等待开始的上限为 10 分钟。录音开始后若 USB 中断，已选中本地通道的录音不会改发云端。出现「待补传」时，重新运行上述命令并加 `--resume`，再在设备上点补传。重启会清除尚未处理的录音和临时草稿。

### Y2 电量显示

顶栏每秒读取一次 GPIO17 的 12 位 ADC。最近五次有效读数去掉最高、最低值，取中间三次的平均值，再校准、换算电压并查表。采样失败或长时间中断会清空窗口。校准不可用时不产生新估算。每次同时核对 PCA9557 P4 的方向、极性和输入，连续两次一致后才采用充电信号。

| 顶栏 | 含义 |
| --- | --- |
| `91%` | 电池供电下的估算。放电时持续偏低 30 秒才下调，短暂回升保持当前值。 |
| `91%*` | 暂时沿用本次开机的最近可信估算，达到 60 秒后隐藏。 |
| 闪电和「充电中」 | P4 稳定指示充电，且有 USB 主机连接或样板外电区间 4350–4550 mV 的佐证。充电电压不参与百分比估算。 |
| `USB` | 检测到外电，P4 未指示充电。不能据此判满。 |
| `--%` | 启动、拔线后等待稳定、复核大幅偏差或缺少可信依据。仅 P4 为低电平时也不显示闪电。 |
| 「电量低」 | 短窗口估算连续三次 ≤10% 时告警，连续三次 ≥15% 后解除。此提示独立于平滑百分比，不控制关机。 |

电池供电启动后先等待约 20 秒，离开已检测到的外电或疑似充电状态后先等待 30 秒。重新估算时，若与上次有效电量相差至少 15 个百分点，额外复核 10 次连续采样，最高与最低估算值相差至多 3 个百分点。满电须在电池供电稳定后再连续五次达到满电档。纯供电适配器未枚举且电压不在上述区间时可能漏报充电，需按板号实测。显示曲线的 10% 档约为 3534–3539 mV，显示保持和负载变化都可能使瞬时实测值落到区间外。

串口 `info` 返回与顶栏同一份采样快照。`battery-log` 按时间从旧到新导出本次启动最近最多 90 条 `battery-sample`。缓存在 PSRAM 中，复位后清空，未分配到内存时可能为空。接入 USB 会改变供电和休眠条件，测纯电池待机时使用外部仪表，事后读取日志要按时间区分插线前后。

| 字段 | 含义 |
| --- | --- |
| `bootId`、`resetReason`、`batterySampleMs` | 区分启动、复位原因及启动后的采样时间。 |
| `batteryPowerState`、`charging`、`usbHost` | 供电判断为 `battery`、`charging`、`usb-idle` 或 `unknown`。不确定时省略 `charging`。 |
| `batteryEstimateState`、`batteryPercent`、`batteryPercentHeld` | `valid` 为有效估算，`held` 为短时沿用，`unavailable` 时省略 `batteryPercent`。 |
| `batteryHoldReason`、`batteryHistoryPercent`、`batteryHistoryAgeSeconds` | 保持原因、本次启动最近的有效估算及距今秒数，历史值过期后仅供诊断。 |
| `batteryAdcRaw`、`batteryAdcFiltered`、`batteryMillivolts`、`batteryCalibrated`、`batteryLow` | ADC 原始值、滤波值、换算电压、校准和告警。外电供电时换算值不代表电芯实测电压。 |
| `p4Input`、`p4Polarity`、`p4Direction`、`p4Consecutive`、`p4ConfirmedMs`、`p4Errors` | 充电信号寄存器值及连续采样、最后确认时间、读取错误。 |
| `idlePowerManagement`、`foregroundLock`、`powerKeyWake`、`powerLatchRequested`、`lastKeyPressMs`、`lastKeyAtMs` | `info` 中的自动省电配置、前台锁、按键唤醒、自锁请求、最近有效按键时长和时间。配置开启不代表芯片已实际进入轻睡眠。UART 调试配置若没有 USB 连接保护，固件不会启动自动轻睡眠，不能用来验收正式配置的待机电流。 |

### 自动息屏和唤醒

Y2 每次读取 FT6336 设置 20 毫秒超时。读取失败会取消本次触摸，检测到松手后再接受新点击。串口 `info` 中的 `touchReads`、`touchErrors`、`touchPresses` 分别统计本次启动以来的读取次数、通信或数据异常次数和物理按下次数。串口模拟点击不计入物理按下次数。

Y2 默认在 30 秒无触控操作后关闭屏幕，ES3C40P 默认为 1 分钟。在「设置 → 自动息屏」可选 30 秒、1 分钟、2 分钟、5 分钟或保持亮屏，重启后保留所选时间。息屏后触摸屏幕即可唤醒，第一次触摸只负责唤醒。Y2 也可以短按电源键唤醒。Y2 息屏后暂停会话和回执轮询，允许在途请求收尾。亮屏后按当前页同步会话、用量、工作站或在线应用市场。已成功应答过的 USB 串口桥也可刷新会话。页面切换、再次息屏或授权失效会取消旧页补读。遇到未完成的快照、读超时或队列忙，按 1、3、8 秒间隔最多补读三次，服从工作站建议并限制在约 25 秒的调度窗口内。旧工作站未提供刷新标记时，只对未知状态或空、过期配额做一次条件补读。仅重试读取，不重放发送、停止或审批。

亮屏时会话列表定期刷新，空闲可写详情、用量和工作站页低频同步。活动任务、占用复查及回执单独跟踪。息屏保持 Wi-Fi 连接，空闲时允许动态调频和自动轻睡眠，USB 主机、录音、传输、配网及升级期间保持前台运行。设备端倒计时结束会亮屏提示。串口 `info` 可读取 `screenAwake` 和 `screenIdleSeconds`。

## 联调

Y2 和 ES3C40P 的消息预览、展开及历史共用 Markdown 排版，支持标题、粗体、列表、引用、行内代码和代码块。表格按数据行展开，逐字段显示列名和值，长行跨页时保留字段上下文。设备先解析再分页，避免从中间截断代码围栏。遇到服务端截断、内容过于复杂或可用内存不足时会提示阅读限制。常用天气、温度、星级和状态图标有单色字形。

新版工作站区分「他端执行」和「被占用」，两种状态都不能直接写入。回答或审批已提交但尚未确认时显示「已提交」，超过约 15 秒后进入「核对中」，等待同一任务的明确结果。恢复可写也不会自动发送草稿。列表显示「待查询」时可打开详情核对。

带消息 ID 的截断消息可点「展开消息」。支持新版接口的工作站在局域网和公网中继下均可单条展开。支持历史浏览时，点「会话历史」可继续翻阅更早的消息。展开和翻页不改变会话的写入凭据或草稿。工作站单条展开仍有长度上限，看到截断提示请在电脑上查看余下内容。

「停止」只针对按下时显示的任务。设备先核对会话和任务号，工作站返回新任务或旧任务已结束时不会发出停止请求。刚发送后还没有任务号、工作站正在停止或没有提供任务号时，停止按钮暂不可用。设备不会把旧点击应用到下一条任务。

「发送」和「放弃」只对按下按钮时看到的草稿生效。提交前如果更换草稿、切换会话或息屏，请回到原会话重新核对。等待后台查询的确认操作最多保留 10 秒。Wi-Fi 固件和 USB 桥在实际发送前会重新读取精简历史，核对会话、工作站和任务状态。预检达到 15 秒或无法确认可写时不会发出新指令。工作站需要支持在精简历史中返回会话 ID。USB 桥请使用与本轮固件配套的版本。

通过 Wi-Fi 发送指令后，如果结果不明，设备会保留并锁定原草稿。保持原会话打开，设备每隔至少 5 秒按原请求号查询回执，最多自动查询 4 次。刷新、重新进入原会话或网络重连后可继续核对。如果回执同时标记为「已接受」和「未记录」，设备仍会保留草稿。确认接收后清空草稿，明确失败后允许重试。点「放弃」会丢弃草稿并停止跟踪，已经发出的指令仍可能执行。重新输入前请先核对历史。

临时断网时保留会话。刷新后若工作站明确告知单条会话不可用，设备会关闭对应阅读页，清除该会话的历史与操作入口。未发草稿仍可从列表的「查看本地草稿」打开。重新获得授权并刷新前只能核对或放弃这份草稿，处理完即可切换会话。收到明确的解绑通知后，设备关闭审批弹窗，清除原工作站的会话缓存和草稿，保留 Wi-Fi 设置。可在「绑定工作站」重新配对。

配对、清除工作站或 Wi-Fi、通过串口配置 Wi-Fi、Relay 或 Studio，以及安装固件更新都可能使设备重启。请先核对待查回执，处理未发草稿、追问输入和临时速记。设备会在写入前检查，并在有未处理内容时提示。仅检查更新不需要清空草稿。临时草稿仍会在断电时丢失。

### 应用导入和 Studio 服务端转写

从「我的应用 → 浏览」可安装内置的「专注计时」。从「浏览」进入已安装的市场应用详情可对比版本。市场有更高版本时会显示「更新」，版本相同时会显示「已是最新版本」。本地应用按 `slug` 识别。导入时请在设备上核对应用名、ID 和版本号。新版可以更新，同版本可以重新安装，旧版本无法直接覆盖新版。如果设备无法读取已安装列表，会暂停写入，请点「重试」。通过应用包安装的计时器按应用分别计时，切换应用或浏览市场时会继续运行。

从设备桌面进入「我的应用 → 导入应用」。手机、电脑与设备连接同一 Wi-Fi 后，手机可扫描屏幕上的二维码，电脑可在浏览器打开屏幕上的地址。进入导入页后再连上 Wi-Fi，或设备 IP 变化时，屏幕会自动更新地址。导入路径固定为 `:8080/import`。可以选择本地 JSON 应用包，或直接试用导入页提供的「声递快速指南」和「休息 5 分钟」。新版导入页遇到导入会话过期时，会尝试重新连接同一地址并保留文件。看到已重新连接的提示后，核对文件并再次点「发送到设备」。如果地址已变更，请重新打开屏幕上的地址。发送后，在设备屏幕上确认安装。应用包直接传到设备。安装后可从桌面打开，在「已安装」中管理。

导入页可下载「声递快速指南」示例 JSON。文件名可自行选择，文件内的 `slug` 以小写英文字母开头，限 2 至 32 位小写英文字母、数字或短横线。若发送按钮一直不可用，请确认网页已完整加载，并在允许 JavaScript 的系统浏览器中刷新。设备也接受以 `/import?` 或 `/` 结尾的页面地址。上传仍需当前会话，目标地址固定为 `/import`。

无法通过 Wi-Fi 导入时，用 USB 连接设备，打开同一个导入界面，再运行 `python tools/install_app.py COM3 path/to/app.json`。将 `COM3` 换成实际串口。设备仍会显示应用名和版本，等待确认。导入文件需使用 UTF-8 编码，含可选 BOM 在内最多 6000 字节。`version` 为 1 至 1000000 的整数。导入页会提示不符合要求的字段。

使用设备屏幕上的配对码绑定工作站后，Studio 自动开通转写。录音时通过 Wi-Fi 上传 Opus 帧，由服务器上的常驻 SenseVoice 模型识别。会话详情按住录音、松手显示草稿，会话查询和提交使用现有 Codex 中继连接。

「语音速记」点一次开始录音，再点一次结束。若开头 4.8 秒全是极低且稳定的底噪，设备提前结束首段，给后续话音留出完整的识别窗口。其他情况下从每段第 6 秒开始寻找停顿。若检测到话音，优先等约 360 毫秒的安静间隔，最迟在 7.92 秒切段。录制时就开始上传，识别结果按顺序追加到草稿。仅含常见中英文句读标点的分段会跳过，不占用草稿位置，正文内的标点保留。对于至少 1 秒、每帧均极弱且能量变化很小的片段，设备按稳定底噪处理，不把识别结果写入草稿。极轻且平稳的声音也可能被忽略。单次录音最多 60 分钟，每份文字草稿最多 64 KiB。实际可录时长还取决于文字量和网络状况。

开始速记需要联网。首帧立即发送，后续实时采集的速记帧尽量合并写入，每组通常 4 帧，额外等待最多约 180 毫秒。停录和已完成的分段不额外等待。遇到上传积压或断网，设备在 PSRAM 中暂存最多 16 段（含采集和上传中的分段，约 1.05 MiB）。分配时预留 512 KiB，内存不足或缓存满会提前停止采集。非空短尾段补足编码帧，零采样不送识别。录音时只显示最新一段文字，结束后可滚动、翻页查看整份草稿。

速记结束后，串口命令 `note-log` 可按时间顺序读取本次启动以来最近 16 条速记回执统计。每条 `note-sample` 记录包含草稿、段号、请求编号、采样数、回包文字字节数、HTTP 状态、尝试次数和底噪判定。重试可能对应同一段。未取得解码采样数时以 0 表示。该记录不含声音和文字内容，重启后清空。

停录后继续按序转写，连续 30 秒没有完成一段时保留未处理音频。已发出请求但尚未收到结果时显示「核对中」，暂不允许重复提交。其余可恢复错误显示「待补传」，已联网时可点「补传」。暂停后可以进入设置，用手机重新配网或直接扫描 Wi-Fi。设备退出配网并重新联网后会继续处理可补传的分段，配网期间不会提交下一段。遇到授权或存储空间问题会提示「补传受阻」。要结束等待，可在「更多」中点「放弃剩余音频」并二次确认，已转写的文字保留。原始音频不写入存储卡，临时文字和未处理音频均会在断电或复位后清空。

串口 `info` 中的 `notePending` 和 `notePaused` 分别表示待转写段数和暂停状态，`unsaved` 提示是否有待处理的录音、草稿或回执。刷机前请先处理这些内容。`internalFree` 和 `dmaLargest` 分别给出可用片内内存和最大的连续 DMA 内存块，单位为字节。

串口 `studio-note-metrics` 包含草稿号 `draft`、段号 `segment`、任务号 `job`、真实采样 `samples`、编码采样 `encodedSamples`、新版 Studio 返回的解码采样 `decodedSamples`、队列深度 `queuedSegments`、此前空段、静音段和纯标点段数 `emptyBefore`、`silentBefore`、`punctuationBefore`、此前累计字节 `bytesBefore` 和本段返回字节 `segmentBytes`。诊断帧不含音频或正文。`attempts`、`httpStatus` 和 `responseMs` 可用于检查重试和响应。普通语音另看 `studio-voice-metrics` 和 `studio-voice-failure`。

两款设备均可在无卡时暂存最多 5 份速记。点「新录」继续录音，在「更多」中切换或丢弃草稿。满 5 份后需先保存或丢弃一份，不自动覆盖。丢弃需二次确认，息屏后需要重新确认。ES3C40P 插入 microSD 卡后可将草稿保存为 `MageAI-Notes` 目录中的 UTF-8 文本，并断网查看或删除历史。义星 Y2 仅支持临时草稿。语音速记可在工作站退出时使用。

串口桥接用于开发联调，使用前需运行与固件协议匹配的本机设备服务，并配置一条测试会话。

USB 桥从工作台列表读取会话状态。历史消息每条最多显示 640 个字符，编码后整帧超过 2048 字节时会缩短并标记截断。发送响应丢失时，桥接端会按原请求号查询一次回执。若仍无法确认，带屏设备会保留并锁定草稿。拿到原请求号后，设备在原会话亮屏时每隔至少 5 秒只查回执，最多自动查询 4 次。串口完全中断、没有收到请求号或始终无法确认时，请在工作站核对。带屏设备的 `link-reset` 保留草稿及待核对状态。

带屏设备使用 `cancel-turn` 传递原任务号。使用 USB 停止任务时请配套运行当前仓库的 `tools/usb_bridge.py`。旧桥没有提供任务号时，设备会禁用停止按钮。

在加载了 ESP-IDF 环境的终端里设置与 Orca 匹配的 `MAGEAI_DEVICE_TOKEN` 和 `MAGEAI_DEVICE_PORT`，然后运行：

```sh
python tools/usb_bridge.py /dev/cu.usbmodemXXXX
```

1. 输入 `ping` 确认设备回应 `pong`，再输入 `list` 查看授权会话。
2. 输入 `open <设备会话 ID>` 读取历史。输入 `draft <测试文本>` 后，设备返回 `draft-ready`。此时可用 `discard` 放弃。
3. 输入 `confirm` 发送。用 `history` 刷新回复和状态，任务仍在执行时可以输入 `cancel`。发送中掉线后，用 `receipt <请求 ID>` 核对。原请求 ID 会在发送前打印到终端，桥接端不会自动重发。

通用配置使用 USB 和串口文本。ES3C40P 配置在同一串口链路上提供屏幕、触控和语音。

## 验证记录

2026-11-10 用 ESP-IDF v5.5.2 编译通过原生 USB 和 UART 两套配置。UART 镜像在 Espressif QEMU 中连接本机 Orca 的专用测试会话，实测读会话与历史、草稿丢弃、确认后只提交一次、查回执和收回 Codex 回复。

同日在 ESP32-S3 v0.2、16 MB Flash、8 MB PSRAM 开发板上通过原生 USB 烧录。烧录前读取并校验了完整 16 MB 原 Flash 备份。通过串口实测启动、会话列表和历史、确认一次只提交一条指令、查询回执、收回 Codex 回复和取消运行中的任务。串口桥接采用逐条确认，避免历史消息成批发送时挤满接收缓冲。

ES3C40P 真机验收通过了左右显示方向、点击 Sessions 选会话、按住录音以及中文离线转写回到草稿。ES8311 的 ASDOUT 接到 GPIO6。用板载麦克风录到的测试语句经 USB 交给 Mac，转写后没有自动进入 Codex 会话。首次语音测试识别到主要内容，个别字仍有偏差。

ES3C40P 性能调试可用串口 `screen-bench`，测量连续 8 次全屏重绘。2026-11-10 在同一块板上各跑 3 轮取中位数。SPI 从 20 MHz 提升至 40 MHz，DMA 双缓冲从 24 行增至 48 行，触控读取间隔缩短至 12 ms，历史改为整批提交。全屏重绘由 145.3 ms/帧降至 78.4 ms/帧。通过 USB 刷新同一份历史并等设备可处理下一条命令，由 1,671 ms 降至 168 ms。全屏重绘数据不等同于局部滚动的帧率。

草稿保存在设备运行内存中。打开同一个会话或刷新历史会保留草稿。ES3C40P 上有草稿时，先处理原会话的草稿，再切换到另一个会话。macOS 上的串口工具会对识别为 Espressif 原生 USB Serial/JTAG（`303a:1001`）的端口在打开前置位 DTR、RTS。其他串口保持原设置。部分串口重连可能重启设备，联调时请先处理草稿。

同一块板的第二轮优化将 DMA 双缓冲增至 64 行，启用性能编译，并将中文字库提高至 18 px、4 位灰阶。全屏重绘降至 69.3 ms/帧，刷新同一份历史降至 153 ms。显示 SPI 仍为 40 MHz。

紧凑版将正文调整为 16 px，并继续使用 4 位抗锯齿。「你」「助手」放在消息正文同一行，草稿区域也略收紧。ES3C40P 真机测得全屏重绘 69.9 ms/帧、刷新同一份历史 154 ms。

2026-11-10 在 ES3C40P 真机验证了同一 Wi-Fi 上的 DHCP、证书验证后的 HTTPS 请求、会话列表、历史、确认后单次提交、回执和自动刷新 Codex 回复。自动验收时 USB 仅提供电源和诊断，USB 数据桥处于关闭状态。Mac 端另外用测试 PCM 验证了经同一 HTTPS 接口返回中文离线转写。

随后拔掉连 Mac 的 USB，改用独立电源。Mac 观测到开发板仍在访问局域网 HTTPS，用户在设备上完成触屏选会话、按住录音、确认发送，并看到无线返回的回复。

扫码版已烧录到 ES3C40P。真机验证了临时热点启动、取消后关停，以及恢复原 Wi-Fi 连接。二维码入网和不同手机热点的扫描结果需用手机复测。

ES3C40P 连接轻量工作站时，实测使用原 Wi-Fi 读取 Codex 旧会话。板载麦克风采集 Mac 播放的「请回复板子测试成功」，本地转写草稿保持在设备上，确认后才提交，设备收到「板子测试成功。」和 `completed`。用串口诊断触发与触屏按钮共用的固件命令，两次取消都收到 `cancelled`，分别覆盖发送尚在等待回执和 Codex 已开始执行。请求和回复均通过 Wi-Fi HTTPS。

同日完成触屏验收。现场选中旧会话，用板载麦克风录音，在屏幕上确认发送。工作站收到指令并返回回复和完成状态。随后现场发送「从一数到8000」，在执行中点 Stop。开发板显示 `cancelled`，工作站也记录到该回合的 `interrupted`。现场转写有过同音字误识，重录后得到可用的草稿。

2026-11-11 烧录新版工作台。开发板通过原 Wi-Fi 自动取得真实 Codex 配额和会话状态。串口诊断验证了板载麦克风采音，并用与触屏共用的固件命令提交普通选项。开发板收到真实 Codex 回合继续后的回复及完成状态。Mac 本地管理页另外用真实命令审批验证了取消，设备凭据无法访问 Mac 审批接口。新版界面的实际触屏点按、14 px 可读性和录音时延留待现场核对。

同日按界面原型重做设备端，重新抓取并检查了 ES3C40P 的 320 × 480 首页、会话、草稿和普通选项画面。首页连续刷新真实数据三次，随后通过原 Wi-Fi 完成发送、点选和接收 Codex 回复。增加界面任务的栈空间，TLS 缓冲改用板载 PSRAM。调试时可在 ESP-IDF 的 Python 环境中运行 `python tools/screen_snapshot.py /dev/cu.usbmodem101 screen.png` 保存当前 LVGL 主屏。

## 固件发布与升级

在 [声递 Studio 固件升级](https://aistudio.gadgetlabs.cn/firmware) 通过 USB 备份和刷机。ES3C40P 与 Y2 使用各自的签名发布包。USB 包初始化两个 7 MiB 应用槽和 OTA 数据，并保留原地址的 NVS 与 PHY 分区。设备端在「设置 → 关于与更新」查询并安装新版本。安装前请先处理会话草稿、待回答内容和未保存的速记。安装过程中会停留在更新页并暂停录音入口。

在 ESP-IDF 5.5.2 环境构建。示例为 ES3C40P，构建 Y2 时在末尾的 `sdkconfig.ota` 前加上 `sdkconfig.yixing-y2`，并换一个构建目录。

```powershell
$defaults = 'sdkconfig.defaults;sdkconfig.s3-16mb;sdkconfig.es3c40p;sdkconfig.ota'
idf.py -B build-ota-es3c40p -D "SDKCONFIG=$PWD/build-ota-es3c40p/sdkconfig" -D "SDKCONFIG_DEFAULTS=$defaults" -D "MAGEAI_RELEASE_VERSION=1.0.23" build
python tools/package_firmware.py build-ota-es3c40p <发布目录> --idf "$env:IDF_PATH" --key <签名私钥路径>
```

打包工具从应用镜像读取版本和板型，并校验分区、写入地址和容量。OTA 应用在偏移 `0x120` 处存放 32 字节板型标识。新工具会拒绝缺少标识或与构建配置不符的镜像。新固件在切换启动分区前也会核对标识。保留原 [6 MiB 分区表](partitions.es3c40p.csv) 供 USB 迁移识别。签名清单绑定板型、版本和文件摘要，发布电脑保存私钥，现有固件和刷机页面内置可信公钥。设备分段下载到空闲槽，传输中断时从当前分段已收到的位置继续，校验整包后才切换启动分区。启动自检确认屏幕、麦克风与 Wi-Fi 初始化。

每次发布 OTA 时，将实际构建的固件源代码提交到 `main`，为同一提交打上 `v<版本号>` 标签，并在 GitHub Releases 上发布源码。构建官方镜像时使用该标签、上述 ESP-IDF 版本和仓库里的依赖锁文件。签名私钥保存在发布机，仓库内置的是验证公钥。

### 离线回归测试

在仓库根目录运行以下命令，测试直接编译当前固件中的处理函数。需要 Python 3、主机 C 编译器和 ESP-IDF 的 cJSON 源码。可用 `--cjson /path/to/cJSON` 指定源码目录。`--ui` 会从项目的 `managed_components/lvgl__lvgl` 编译主机版 LVGL，检查 Y2 和 ES3C40P 的中英日界面。省略它可单独测试任务切换、历史分页、审批、发送前校验、回执、语音草稿、Y2 息屏唤醒、速记弱网故障、重启前的草稿保护、应用安装和导入地址恢复。还会模拟 Y2 的按键中断、按键轮询、轻睡眠引脚设置失败、ADC 校准和 P4 采样。测试模拟麦克风、网络、非易失存储和时钟，不连接工作站或真实设备。加上 `--board-pool` 会使用与屏幕板相同的 64 KiB LVGL 基础内存池，验证扩展内存分配失败时的阅读界面。

```sh
python3 tests/firmware_regression.py --ui --sanitize
python3 tests/firmware_regression.py --ui --board-pool --sanitize
```

在 ESP-IDF 5.5.2 环境下，使用相同测试版本号分别构建两块板的 OTA 镜像，再构建一份非 OTA 屏幕板镜像。以下检查使用本机 C 编译器和模拟串口，无需设备或签名密钥。按实际目录调整最后一条命令。

```sh
cc -I main main/yixing_y2_battery_estimate.c tests/yixing_y2_battery_estimate_test.c -o /tmp/n5-y2-test
/tmp/n5-y2-test
for mode in h u c r; do /tmp/n5-y2-test "$mode" || exit 1; done
cc tests/sd_media_file_test.c -o /tmp/n5-sd-test && /tmp/n5-sd-test
cc tests/workstation_send_test.c -o /tmp/n5-send-test && /tmp/n5-send-test
cc tests/agent_link_test.c -o /tmp/n5-agent-link-test && /tmp/n5-agent-link-test
cc -I main tests/chat_markdown_test.c main/chat_markdown.c main/third_party/md4c/md4c.c -o /tmp/n5-markdown-test && /tmp/n5-markdown-test
cc tests/es3c40p_strings_test.c -o /tmp/n5-strings-test && /tmp/n5-strings-test
cjson="$IDF_PATH/components/json/cJSON"
for sd in 0 1; do
    cc -I "$cjson" -DCONFIG_MAGEAI_ES3C40P=$sd tests/relay_content_test.c main/app_package.c "$cjson/cJSON.c" -o /tmp/n5-content-test || exit 1
    /tmp/n5-content-test || exit 1
done
python tests/board_console_test.py
python tests/package_firmware_test.py "$IDF_PATH" build-ota-yixing-y2 build-ota-es3c40p build-es3c40p-dev
```

## 开源许可证

项目自有固件源码使用 [Apache License 2.0](LICENSE)。[MD4C](main/third_party/md4c/LICENSE.md)、[stb_image](main/vendor/stb_image.h) 和 [Noto Sans CJK](main/fonts/NotoSansCJK-OFL.txt)、[Geist](main/fonts/Geist-OFL.txt) 保留各自许可。ESP-IDF 管理的依赖由组件管理器按 `dependencies.lock` 下载，遵循各自的许可。Espressif 音频编解码组件的许可要求与 Espressif 产品配合使用。
