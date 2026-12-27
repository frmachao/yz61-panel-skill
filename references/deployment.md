# YZ61 V3.2 部署与验收

## 主机准备

已验证 Apple Silicon macOS。需要 Python 3.12+、CMake、Git、curl，以及 Android SDK Platform-Tools 中的 ADB。虽然它提供 USB ADB，这块面板运行的是 Buildroot Linux。沿用设备现有的 USB ADB，不开启网络调试。插线后保持只有这一个 USB ADB 设备。若主机 ADB 不在 PATH，可用 `PANEL_ADB` 指定其绝对路径。

核实实物板标后，在仓库根执行：

```sh
python3 tools/install-ui.py check
python3 tools/install-ui.py backup
bash tools/build-native.sh
```

`check` 核对原厂内核、设备指纹、帧缓冲及正常启动条件，`backup` 额外核对原厂启动脚本版本，并把 `S70YZ61_UPDATE` 和 `uirun.sh` 的校验副本放在本机 `work/factory-launchers/`。这些文件只用于界面回退。若 ADB 未连接，请业主检查数据线和设备的正常供电。校验不符时不要自行放宽条件。

## 先试界面

面板当前须处于原厂界面。预览会暂停 Qt 并暂时独占触摸，原厂后台继续运行。预览结束自动恢复原界面。预览期间不启动网易云。

```sh
python3 tools/preview.py --seconds 120
```

检查画面和触摸。一次只运行一个预览。恢复后确认原厂界面和触摸可用，再进行正式安装。

## 安装

新界面常驻需要蓝牙代理。先编译：

```sh
python3 tools/bootstrap-host.py
bash tools/build-bluetooth-agent.sh
```

只安装新版界面时执行 `python3 tools/install-ui.py install`。如业主选择联网源：

```sh
bash tools/build-netease.sh
python3 tools/install-ui.py install --with-netease
```

联网服务默认使用设备系统信任库。初次安装生成权限为 0600 的本机配置，已有配置和登录会话保留。扫码由业主自己完成。实机 MPlayer 没有 HTTPS，在线流由本地代理转给 ALSA 播放器。

安装脚本校验备份与目标文件，保留原厂启动脚本及更新路径。安装通过后，经用户授权执行 `adb -d reboot`；若使用自定义 `PANEL_ADB`，调用对应二进制。实机曾在开机约 5 秒出现选择器，默认约 14 秒进入新版。首次验收优先选择一次原厂，确认画面与触摸可用，再重启验证默认新版。

## 验收

- 用 `python3 tools/install-ui.py status` 确认安装状态和启动脚本校验。确认新版运行时 `app_main` 仍在，原厂 Qt 未同时运行。
- 实测触摸、短按电源键熄屏与亮屏、自动锁屏档位跨重启。长按关机和再次开机需由业主在实机完成，区分按键时长与系统启动时间。
- 启用网易云时，由业主扫码后验证歌单。请业主选用其账号有权播放的曲目，验证播放、暂停和切换音源后的停止。界面出现歌单只证明授权和元数据有效。
- 蓝牙重连以及 AUX、TF 的听音与格式兼容性由业主本机验收。把未验证的功能留为待验证。
