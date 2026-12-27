# 右转 YZ61 面板改造 Skill

精装房交付的背景音乐面板也可以换个首页。这套 Skill 帮 Agent 在**右转 YZ61 V3.2** 上构建新版界面，保留开机时的原厂入口，并可让面板直接扫码登录网易云音乐，浏览歌单和在线播放。

| 开机选择 | 新版首页 |
| --- | --- |
| ![实机开机选择界面](assets/screenshots/boot-choice.png) | ![实机新版首页](assets/screenshots/home.png) |
| **音源选择** | **声音与显示** |
| ![实机音源选择界面](assets/screenshots/sources.png) | ![实机声音与显示界面](assets/screenshots/sound-display.png) |

## 让 Agent 帮你做

1. 确认设备是 **YZ61 V3.2、君正 X1830**。准备一条支持数据传输的 Micro-USB 线和一台能运行 Agent 的电脑。当前随仓库提供的构建路线已在 Apple Silicon Mac 环境验证。
2. 在 Agent 中打开本仓库，或让它先运行 `git clone https://github.com/frmachao/yz61-panel-skill.git`。把 [PROMPT.md](PROMPT.md) 的提示发给 Agent。Codex 用户也可以把整个仓库放进 `~/.codex/skills/yz61-panel-skill`，然后调用 `$yz61-panel-skill`。
3. Agent 会核对设备、备份原厂启动脚本，按你选的范围预览或安装。网易云登录用你自己的手机扫码。如果安装后想恢复，Agent 可以通过 USB ADB 恢复原厂启动。

**先核对板号再改。** 已知实机指纹是 X1830 / MIPS32r2、Linux 3.10.14、480×480。相同外壳或商品名并不保证板子相同。这套方案沿用面板原有 Linux、驱动与音频服务，通过 USB ADB 部署新版，不刷 U-Boot、内核或 NAND。网易云使用非官方接口，播放范围由账号授权和服务端决定，协议变化可能让接入失效。

- [Agent Skill](SKILL.md)
- [设备准备、构建、安装与验收](references/deployment.md)
- [原厂回退与故障定位](references/recovery.md)

流程受 [CleanYourTV](https://github.com/Gathin23/cleanyourtv) 启发，采用可复制的提示、固定脚本、实机核对和回退。网易云客户端的第三方来源与许可见 [网易云参考代码许可](tools/netease-client/LICENSE.ypm-plugin-netease)，构建依赖见 [原生第三方组件](native/THIRD_PARTY.md)。
