# YZ61 V3.2 部署与验收

## 主机准备

当前常驻安装仅支持 Apple Silicon macOS；`tools/bootstrap-host.py` 会拒绝非 `Darwin/arm64` 主机。需要 Python 3.12+、CMake、Git、curl，以及 Android SDK Platform-Tools 中的 ADB。虽然它提供 USB ADB，这块面板运行的是 Buildroot Linux。沿用设备现有的 USB ADB，不开启网络调试。插线后保持只有这一个 USB ADB 设备。若主机 ADB 不在 PATH，可用 `PANEL_ADB` 指定其绝对路径。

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

联网服务默认使用设备系统信任库。初次安装生成权限为 0600 的本机配置，已有配置和登录会话保留。扫码由业主自己完成。原厂 MPlayer 不支持 HTTPS；账户数据仅留在指定面板。

安装脚本校验备份与目标文件，保留原厂启动脚本及更新路径。安装通过后，经用户授权执行 `adb -d reboot`；若使用自定义 `PANEL_ADB`，调用对应二进制。实机曾在开机约 5 秒出现选择器，默认约 14 秒进入新版。首次验收优先选择一次原厂，确认画面与触摸可用，再重启验证默认新版。

## 验收

- 用 `python3 tools/install-ui.py status` 确认安装状态和启动脚本校验。确认新版运行时 `app_main` 仍在，原厂 Qt 未同时运行。
- 实测播放/曲库/音频/设置四标签往返（歌单、滚动位置应保留），浏览音源不开始播放，启用才交接。 新版实机冷启动不选音源，功放音量即为 27%（8/30）；已验证调低及恢复。功放寄存器不可读回，显示基于成功写入档位，并非上次音量持久化。短按熄屏/亮屏、自动锁屏持久化、长按关机/开机由业主在实机完成；长按达到阈值即重启，新进程需按键稳定松开一秒才接受下一次按压。
- 启用网易云时，由业主扫码后验证歌单及重启后登录恢复；临时连接失败不等于退出账号。由业主验证授权范围内的实际听音、播放控制和切源停止。列表存在只证明授权和元数据可用。
- 蓝牙重连、AUX、TF 的听音及格式兼容性由业主本机验收。TF 进度、定位、循环、重新扫描通过合成测试，实际插卡听音仍待验收；封面跨日换图和进度读取以实际后端状态为准，不估算。
