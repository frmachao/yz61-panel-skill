# 面板部署与验收

## 主机与设备兼容性

- **构建主机：**Apple Silicon macOS 已实测；Intel Mac、x86_64/arm64 Linux（包括 Windows WSL）可以使用对应宿主工具链尝试交叉编译，尚未完整实机验收。最终目标始终是 Linux MIPS 小端，不是宿主架构。Windows 原生暂不提供 shell 构建入口；WSL 需让 Linux 环境能够使用 USB ADB（例如 USB 设备转接），无法可靠连接和回退时只构建，不安装。
- **已验证设备：**YZ61 V3.2，主板标记 `61-000-H16-M10-A35`，君正 X1830 / MIPS32r2 小端，Buildroot Linux 3.10.14，480×480 framebuffer（32 bpp、stride 1920），`/dev/input/event0`，PT2314 功放（`/dev/i2c-1`，地址 `0x44`），GPIO42 静音、GPIO43 电源键，ALSA `audiosound`，BlueZ/BlueALSA，`wlan0`、`/mnt/sdcard`。
- **其他设备：**板号、外壳或商品名不作为硬性门槛。相同 CPU 也不足以证明兼容；确认上述板级硬件（包括音频和 GPIO 接线）、显示/触摸接口、系统及启动脚本，与已验证设备一致才继续。优先查主板标识和现有系统的只读证据；无法确认、启动脚本哈希不同或启动行为不一致时，仅调查或构建，不安装。不要修改校验值来迁就未知设备。

准备 Python 3.12+、CMake、Git、curl、ADB（Android SDK Platform-Tools）。沿用面板原有 USB ADB，不开启网络调试。保持只有一个 USB ADB 设备；ADB 不在 PATH 可设 `PANEL_ADB` 为其绝对路径。

WSL 使用 usbipd 转接时，面板重启或 USB 重新枚举可能令转接失效。安装前先在未改动面板的情况下验证一次拔插／重连：必要时在 Windows 重新执行 `usbipd attach --wsl --busid <BUSID>`，在 WSL 重新确认 `adb devices` 及 `check` 通过。面板重启后同样需要确认可恢复 USB ADB；无法可靠重新连接就只构建，不安装。

## 构建与只读检查

构建无需连接面板，有完整工具链即可先尝试：

```sh
bash tools/build-native.sh
python3 tools/bootstrap-host.py
bash tools/build-bluetooth-agent.sh
# 可选：bash tools/build-netease.sh
```

脚本按宿主 OS/架构下载固定版本 Zig 和 Go，校验官方 SHA-256。预览和安装会拒绝非 MIPS32/MIPS32r2 小端 O32 可执行文件。

连接面板、核实硬件兼容性后执行：

```sh
python3 tools/install-ui.py check
python3 tools/install-ui.py backup
```

`check` 只读核对内核、设备指纹、帧缓冲、功放、GPIO、ALSA 接口、正常启动条件及原厂启动脚本版本；`backup` 再次核对并把 `S70YZ61_UPDATE` 和 `uirun.sh` 的校验副本放在本机 `work/factory-launchers/`。这些文件只用于界面回退。若 ADB 未连接，请业主检查数据线和设备的正常供电。校验不符时不要自行放宽条件。

## 先试界面

面板当前须处于原厂界面。预览会暂停 Qt 并暂时独占触摸，原厂后台继续运行。预览结束自动恢复原界面。预览期间不启动网易云。

```sh
python3 tools/preview.py --seconds 120
```

检查画面和触摸。一次只运行一个预览。恢复后确认原厂界面和触摸可用，再进行正式安装。

## 安装

按上面的构建和备份流程完成所需组件。只安装新版界面时执行 `python3 tools/install-ui.py install`。如业主选择联网源：

```sh
bash tools/build-netease.sh
python3 tools/install-ui.py install --with-netease
```

网易云使用非官方接口，播放范围由账号授权和服务端决定，协议变化可能导致失效。联网服务默认使用设备系统信任库。初次安装生成权限为 0600 的本机配置，已有配置和登录会话保留。扫码由业主自己完成。原厂 MPlayer 不支持 HTTPS；账户数据仅留在指定面板。

安装脚本校验备份与目标文件，保留原厂启动脚本及更新路径。安装通过后，经用户授权执行 `adb -d reboot`；若使用自定义 `PANEL_ADB`，调用对应二进制。实机曾在开机约 5 秒出现选择器，默认约 14 秒进入新版。首次验收优先选择一次原厂，确认画面与触摸可用，再重启验证默认新版。

## 验收

- 用 `python3 tools/install-ui.py status` 确认安装状态和启动脚本校验。确认新版运行时 `app_main` 仍在，原厂 Qt 未同时运行。
- 实测播放/曲库/音频/设置四标签往返（歌单、滚动位置应保留），浏览音源不开始播放，启用才交接。 新版实机冷启动不选音源，功放音量即为 27%（8/30）；已验证调低及恢复。功放寄存器不可读回，显示基于成功写入档位，并非上次音量持久化。短按熄屏/亮屏、自动锁屏持久化、长按关机/开机由业主在实机完成；长按达到阈值即重启，新进程需按键稳定松开一秒才接受下一次按压。
- 启用网易云时，由业主扫码后验证歌单及重启后登录恢复；临时连接失败不等于退出账号。由业主验证授权范围内的实际听音、播放控制和切源停止。列表存在只证明授权和元数据可用。 歌单顶部下拉刷新元数据、封面及数量；长歌单每页 30 首，通过上下页按钮浏览。当前播放队列仅含本页曲目。合成测试覆盖数量纠正、170 首分页及刷新状态；实机已验证下拉及详情打开前的数量纠正，170 首完整分页仍待验收。
- 实机已验证蓝牙名称、Wi-Fi 密码和隐藏网络 SSID 的触摸键盘，包括英文大小写、数字、符号与退格、密码显隐；取消草稿不连接网络、不保存名称。键盘默认底部对齐，必须显式按左上角布局。可用 `cmake --build .tools/build/native --target test-panel-keyboard` 构建 headless 回归程序，经 USB ADB 放到兼容面板的临时目录运行，不访问网络、音频或物理触摸设备。
- 蓝牙重连、AUX、TF 的听音及格式兼容性由业主本机验收。TF 进度拖拽定位、循环、重新扫描通过合成测试，实际插卡听音仍待验收；在线和蓝牙进度只读，不模拟定位；封面跨日换图和进度读取以实际后端状态为准，不估算。
