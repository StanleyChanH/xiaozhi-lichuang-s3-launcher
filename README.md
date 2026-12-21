# xiaozhi-lichuang-s3-launcher

[![Build firmware](https://github.com/StanleyChanH/xiaozhi-lichuang-s3-launcher/actions/workflows/build.yml/badge.svg)](https://github.com/StanleyChanH/xiaozhi-lichuang-s3-launcher/actions/workflows/build.yml)

立创·实战派 ESP32-S3 的开机启动器，后面接着 [小智 AI](https://github.com/78/xiaozhi-esp32)。

开机先进入「实战派启动器」：只有选中「小智 AI」才启动小智；其余 10 个入口是用来演示板载硬件的小功能，随时可以退回选择界面。

<img src="docs/screenshots/menu.png" alt="启动器主菜单：左边是高亮的「小智 AI」卡片，右边是十个功能的图标；右图为高亮移到「相机」上" width="880">

左边的「小智 AI」卡片下面实时显示电量、电压和空闲内存（没有电量计的板子只显示内存）；底部一行说明当前高亮的功能。

- **只适配立创·实战派 ESP32-S3**（小智里的板型 `lckfb/szpi-esp32s3`）。
- **不是小智的 fork**。仓库里只有启动器，以及把它接到小智上的两个补丁；小智源码不在这里。
- **CI 自动跟进小智的新版本**：每天检查一次，有新版本就套上启动器重新编译并发布固件，见[小智版本同步](#小智版本同步)。

## 功能

| 序号 | 名称 | 演示的硬件 | 操作 |
| --- | --- | --- | --- |
| 1 | 小智 AI | Wi-Fi、麦克风、喇叭 | 选中后启动小智 |
| 2 | 系统信息 | 屏幕 | 芯片、内存、固件版本，以及触摸、摄像头、音频、姿态传感器的自检；带电量计的板子还显示电量、电压、电流；BOOT 短按或 `r` 刷新，列表可滑动 |
| 3 | 工具箱 | 触摸屏、喇叭 | 三个日常小工具，顶部标签或 BOOT 短按切换：**计算器**（四则运算，先乘除后加减；串口输入 `0-9 + - * / .` 和 `=`，`c` 清空、`d` 退格）；**秒表**（开始/暂停、计次、清零，串口空格、`l`、`r`）；**倒计时**（1/3/5/10 分钟预设，到点喇叭鸣三声，串口空格开始/暂停、`r` 重置） |
| 4 | 天气看板 | Wi-Fi、屏幕 | 自动定位并获取天气：实时天气、5 天预报、湿度 / 风速 / 气压 / 能见度 / 紫外线 / 空气质量 / 日出日落、24 小时气温与降水概率曲线；BOOT 短按或 `r` 刷新 |
| 5 | 相机 | GC2145 摄像头 | 实时取景（约 15 帧/秒）；点画面或「定格」暂停；「滤镜」切换镜像 / 灰度 / 负片 |
| 6 | 录音机 | ES7210 双麦克风、ES8311 + 喇叭 | 「录音」或 BOOT 短按录 5 秒，自动回放，显示两路实时电平 |
| 7 | 频谱分析 | 麦克风 | 对着说话或唱歌，显示 32 段频谱、峰值频率和声级 |
| 8 | 音调播放 | 喇叭 | BOOT 短按切换 单音 / 扫频 / 小星星；「+」「−」换音；滑条调音量 |
| 9 | IMU 姿态 | QMI8658 六轴 IMU | 倾斜、摇晃开发板（加速度、角速度、俯仰/横滚、温度；水平滚球朝低的一侧滚动）；BOOT 短按重新校准 |
| 10 | TF 卡 | microSD 卡槽（SDMMC） | 插卡后自动挂载；列表可上下滑动；「读写测试」测速度并留下一个 `launcher_test.txt` |
| 11 | Wi-Fi 扫描 | ESP32-S3 Wi-Fi | 进入后自动扫描，按信号强度排序；BOOT 短按重扫；黄色为开放网络 |

<img src="docs/screenshots/apps.png" alt="主菜单、高亮移动、系统信息、工具箱（计算器、秒表、倒计时）、天气看板、相机、录音机、频谱分析、音调播放、IMU 姿态、TF 卡各页的截图" width="760">

系统信息页里的 MAC 地址在截图里做了打码；Wi-Fi 扫描页会拍到周边的热点名称，没有放进来。

进入 Wi-Fi 扫描后再启动小智，联网不受影响：每次扫描结束都会完全卸载 Wi-Fi 驱动，小智启动时重新初始化。

## 天气看板

菜单第 4 项「天气看板」是一个天气仪表盘：大图标和当前温度、5 天预报、8 项实时读数（湿度、风速、气压、能见度、紫外线、空气质量、日出、日落），以及 24 小时气温曲线和降水概率柱状图；底部状态栏显示更新时间、Wi-Fi 信号、电量和数据来源。

- 数据来自 [Open-Meteo](https://open-meteo.com)（预报、逐小时和空气质量）和三个公网 IP 定位服务（[ipwho.is](https://ipwho.is)、[FreeIPAPI](https://freeipapi.com)、[BigDataCloud](https://www.bigdatacloud.net)），都是免费、免 API Key 的服务；定位按出口 IP 判断，不读取 GPS。三个定位库的结果会互相核对，取其中距离最近、地点一致的两个作为城市和坐标（移动网络的出口 IP 在各个库里常被归到相邻城市，只信一家容易被带偏），城市名优先取中文。
- 联网用的是小智配网时保存的 Wi-Fi 列表（和小智共用 NVS 里同一份配置）。**所以要先在「小智 AI」里配好 Wi-Fi**，天气看板才能取数；第一次进入看板只会显示「未配置 Wi-Fi，请先进入小智配网」。
- 每次进入、按 `r` / BOOT 短按，以及停留在看板期间每 10 分钟，都会重新定位并刷新城市和天气；看板会临时启动 Wi-Fi 站模式、拉取数据、再完整卸载，小智之后启动的联网不受影响。
- 城市名来自网络，字库不可能收全所有汉字，所以看板的地名用小智公共字库（assets 分区里的 Noto Sans SC 常用字，约 6800 字）做后备显示。
- 断网或热点不可达时会保留上一份数据并提示失败原因；没有地理定位或 API Key 需要配置。

## 电池电量

带电池的板子（原理图里的 `Battery Gauge`，电量计型号 SY6302，挂在板子的 I2C 总线上）会多出几处电量显示：

- 启动器标题栏右侧：电池图标和百分比，充电时变绿，20% 以下变黄，10% 以下变红，每 5 秒刷新。
- 「小智 AI」卡片下方：电量、电压。
- 「系统信息」里的「电池」一栏：电量、电压、电流（充电中 / 放电中 / 静置）。
- 小智自己的状态栏：电池图标，和小智支持的其他带电池的板子一样。

没有电量计的板子（最初的实战派没有电池电路）不显示这些内容：标题栏右侧没有电池图标，「系统信息」里没有「电池」一栏，小智的状态栏也照旧。

> **关于 SY6302 的寄存器**：这颗电量计的公开资料只有两页简介，没有寄存器表。这里用的几个寄存器（电压 `0x00`、电流 `0x04`、满充容量 `0x08`、电量 `0x0E`、剩余容量 `0x36`，16 位小端）是在板子上实测确定的：电量百分比和「剩余容量 ÷ 满充容量」对得上（1815 ÷ 1898 ≈ 96%）；用电池供电放了一夜后电量从 96% 降到 64%，接回 USB 后读到 +512 mA 的充电电流，之后百分比回到 96%。低电量一段（20% 以下）和「放电中」的判定还没有实际走过；如果你发现百分比和实际不符，欢迎提 Issue。

## 操作方式

| 操作 | 触摸屏 | BOOT 键 | 串口控制台 |
| --- | --- | --- | --- |
| 选择功能 | 点功能图标 | 短按移动高亮，**长按 1.5 秒**确认 | 输入序号（10 以上连着输两位），或 `h/j/k/l` 移动后回车 |
| 功能内的主操作 | 点屏幕上的按钮 | 短按 | `b`（模拟短按） |
| 退出功能 | 点左上角「返回」 | **长按 1.5 秒** | `q` 或 `B`（模拟长按） |
| 截图 | — | — | `s`，屏幕画面以 base64 JPEG 输出 |
| 从小智回到启动器 | 按 **RESET** 键重启 | — | `q` |

串口控制台的波特率是 115200。小智运行期间按 RESET 键或串口 `q` 回到启动器，NVS 里的设置不受影响。

## 下载和烧录

固件在 [Releases](https://github.com/StanleyChanH/xiaozhi-lichuang-s3-launcher/releases) 页面，每个版本一个压缩包 `xiaozhi-<小智版本>_lichuang-dev.zip`，解压后是 `firmware` 目录：

| 文件 | 烧录地址 | 说明 |
| --- | --- | --- |
| `xiaozhi.bin` | 0x20000 | 应用程序（约 3.2 MB） |
| `bootloader.bin` | 0x0 | 与官方固件相同，一般不用重烧 |
| `partition-table.bin` | 0x8000 | 与官方固件相同 |
| `ota_data_initial.bin` | 0xd000 | 让 bootloader 从 ota_0 分区启动 |
| `generated_assets.bin` | 0x800000 | 语音提示音等资源 |
| `merged-binary.bin` | 0x0 | 以上文件合并成一个。**写到 0x0 会连带擦掉 0x9000 处的 NVS（Wi-Fi 配置等）** |

`firmware` 里还有 `flash_args`（烧录地址表）、`SHA256SUMS`（校验值）和 `BUILD_INFO`（基于的小智版本、实际使用的 ESP-IDF 版本、编译时间）。

从官方固件换过来，只更新应用程序即可，Wi-Fi 配置会保留（`COM4` 换成你的端口）：

```
esptool --chip esp32s3 --port COM4 --baud 921600 write-flash 0x20000 firmware/xiaozhi.bin 0xd000 firmware/ota_data_initial.bin
```

全部烧写（bootloader、分区表、应用程序、资源，同样保留 NVS）：

```
cd firmware
esptool --chip esp32s3 --port COM4 --baud 921600 write-flash @flash_args
```

`esptool` 来自 `pip install esptool`，或者任意一个 ESP-IDF 命令行窗口。烧完自动复位。

想回到官方原版固件，刷小智官方 Release 里的 `merged-binary.bin`（地址 0x0，会清 NVS，需要重新配网）。

## 本地编译

1. 安装 ESP-IDF。小智 v2.6.0 的官方固件和 CI 用的是 v6.1（镜像 `espressif/idf:release-v6.1`），见 [`upstream.conf`](upstream.conf) 里的 `IDF_IMAGE`。
2. 克隆本仓库，把 `tools\idf_env.example.cmd` 复制成 `tools\idf_env.cmd`（不入库），填上你的 ESP-IDF 路径。在「ESP-IDF Command Prompt」里运行则不需要这一步。
3. 编译：

```
tools\build.cmd
```

固件输出到 `firmware\`。Linux / macOS 在 ESP-IDF 环境里运行 `python tools/build.py`。

编译时小智源码放在工作目录里（默认是本仓库旁边的 `xiaozhi-esp32`，可以用环境变量 `XIAOZHI_SRC` 或 `--src` 改），第一次自动克隆，然后套上补丁和启动器。**这个路径不能带中文等非 ASCII 字符**，xtensa 工具链处理不了。

编译命令和小智官方 CI 的是同一条：

```
python scripts/build.py lckfb/szpi-esp32s3 --name lichuang-dev --language zh-CN
```

板型名保持 `lichuang-dev`，小智服务器照常识别这台设备。

## 改代码

小智源码不在仓库里，启动器分成两部分放：

| 目录 | 内容 | 怎么改 |
| --- | --- | --- |
| `overlay/` | 小智里**新增**的文件，就是启动器本体（`main/launcher/`） | 直接改 |
| `patches/` | 对小智**原有**文件的改动（启动入口、关闭自动升级、板级支持） | 在工作目录里改，再导出成补丁 |

`python tools/source.py prepare` 把这两部分套到工作目录的小智源码上：先 `git am` 打补丁，再把 `overlay/` 拷进去。之后在工作目录里编译、调试。

改完了导回仓库：

```
python tools/source.py export
```

`export` 把 `overlay/` 目录里的改动拷回仓库；对补丁涉及的文件，要先在工作目录里提交（`git commit -a`），`export` 再把这些提交重新生成为 `patches/`。工作目录里有没导出的修改时，`prepare` 会拒绝执行，免得覆盖掉。

把启动器移到另一个小智版本上也是同一条路：`python tools/source.py prepare --ref v2.7.0`。补丁套得上就能直接编译；套不上会停在冲突处，在工作目录里解决、`git am --continue`，再 `export`，它会把 `upstream.conf` 一起改成新版本。CI 的版本同步遇到冲突时就是这样处理的，只是需要人来解决冲突那一步。

改了界面上的文字或图标要重新生成字库（脚本会自动收集 `main/launcher` 里用到的汉字）：在工作目录里运行 `python scripts/launcher/gen_fonts.py`，然后 `export`。

界面的底图是脚本画出来的：`python scripts/launcher/gen_background.py` 重新生成 `main/launcher/images/` 里的 `background.png` 和对应的 C 数组（需要 Pillow）。配色、玻璃卡片、霓虹按钮这些公共样式都在 `main/launcher/launcher_ui.h` 和 `launcher_ui.cc` 里，改一处，菜单和所有功能页一起变。

## 小智版本同步

[`upstream.conf`](upstream.conf) 记录当前基于的小智版本（`XIAOZHI_TAG`、`XIAOZHI_COMMIT`）和 CI 用的 IDF 镜像。

[`.github/workflows/sync.yml`](.github/workflows/sync.yml) 每天 UTC 02:23（北京时间 10:23）运行一次：

1. 查小智的最新 Release，和 `upstream.conf` 里的版本比较。一样就结束，不花编译时间。
2. 有新版本：把补丁套到新版本上（`git am -3`，三方合并），拷入 `overlay/`，用小智官方 CI 在那个版本使用的 IDF 镜像编译。
3. **编译通过**：把新的版本号提交到 `main`，打 tag `v<小智版本>-launcher.<序号>`，发布带固件的 Release，并关闭之前同步失败的 Issue。全程不需要人工操作。
4. **补丁冲突或编译失败**：开一个带 `xiaozhi-sync` 标签的 Issue，写明处理步骤。按步骤解决并推送后，在 Actions 里手动运行一次 **Sync Xiaozhi version** 工作流来发布固件。

也可以手动运行这个工作流：Actions → Sync Xiaozhi version → Run workflow。可以指定一个小智 tag 来试编译；不勾选 `publish` 就只编译、发布为构建产物。

推送和 Pull Request 会运行 [`.github/workflows/build.yml`](.github/workflows/build.yml)，只编译并把固件作为构建产物上传。

> **关于 ESP-IDF 版本**：`IDF_IMAGE` 用的是 Espressif 的镜像标签（如 `espressif/idf:release-v6.1`），这个标签会随 IDF 分支的更新而前移。所以不同时间编译的固件，ESP-IDF 版本可能不一样，即使小智版本相同。每个固件包的 `BUILD_INFO` 和 Release 说明里都写着实际使用的版本。需要完全可复现的话，把 `IDF_IMAGE` 固定成镜像摘要（`espressif/idf@sha256:…`）。

> GitHub 会在公开仓库 60 天没有任何活动时停掉定时工作流。小智很久没发版的话，到 Actions 页面重新启用即可。

## 已知限制

- 启动器字库只包含界面用到的汉字（约 360 个）、ASCII 和界面上的四十来个图标。TF 卡文件名、Wi-Fi 名称，以及天气看板里没有出现在后备字库中的生僻地名汉字无法显示。
- 小智的自动 OTA 升级已关闭，否则官方固件一发新版本，启动器就会被覆盖。升级靠本仓库的 Release，版本检查本身还在。
- 小智启动后没有退出的接口，回到启动器需要重启（RESET 键或串口 `q`）。
- 只在立创·实战派 ESP32-S3（N16R8）上验证过；小智的同名 C3 版本不在范围内。
- 电量百分比来自板上的 SY6302 电量计，寄存器含义是实测确定的（见[电池电量](#电池电量)），低电量一段还没有验证过。

## 开发时用的硬件测试

`tools/launcher_test.py` 通过串口控制设备：重启、等待菜单、依次打开每个功能、截图、退出，检查日志里的报错和内存变化。

```
pip install pyserial
python tools/launcher_test.py boot              # 重启并截一张菜单
python tools/launcher_test.py apps              # 逐个打开所有功能
python tools/launcher_test.py bootkey           # BOOT 键逻辑
python tools/launcher_test.py xiaozhi --dwell 30 --screenshot
```

按键从一个串口发出，输出从另一个串口读取（`--key-port`、`--out-port`）：这块板的 CH340 串口在连续输出较多数据时会丢字节，截图走原生 USB 口才完整。`tools/flash.py` 用 esptool 按 `flash_args` 烧录，不碰 NVS。

## 许可

MIT，见 [LICENSE](LICENSE)。启动器建立在小智（[78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)，MIT 许可）之上；字库由思源黑体（SIL Open Font License 1.1）生成，菜单图标取自 Font Awesome 5 Free（字体同样是 SIL OFL 1.1），许可文本在 `overlay/main/launcher/fonts/`。
