# YZ61 面板改造 · Agent Skill

让 AI Agent 把精装房的背景音乐控制面板改成现代 480×480 触屏播放器。保留原厂开机入口，支持蓝牙、TF 卡、AUX、Wi-Fi、音效和可选的网易云音乐。**无需刷机或更换硬件。**

## 怎么用

1. 用支持数据传输的 USB 线连接自己的面板与电脑。
2. 把本仓库链接和 [PROMPT.md](PROMPT.md) 发给能操作电脑的 Agent（如 Codex、Claude Code）。Agent 会检查、构建、备份、预览，经你同意后安装。

Codex 用户也可克隆到 `~/.codex/skills/yz61-panel-skill`，调用 `$yz61-panel-skill`。

已实测 YZ61 V3.2；其他硬件与固件兼容的面板也可尝试，不能只凭外观或商品名判断。Apple Silicon Mac 已实测；其他主机见 [兼容性与部署](references/deployment.md#主机与设备兼容性)。

| 播放 | 曲库 |
| --- | --- |
| ![播放主页](assets/screenshots/v2/player.png) | ![曲库与音源](assets/screenshots/v2/sources.png) |
| **音频** | **设置** |
| ![音频设置](assets/screenshots/v2/audio-volume.png) | ![系统设置](assets/screenshots/v2/settings.png) |

[Skill](SKILL.md) · [部署与验收](references/deployment.md) · [原厂回退](references/recovery.md) · [依赖许可](native/THIRD_PARTY.md) · [网易云参考代码许可](tools/netease-client/LICENSE.ypm-plugin-netease)

灵感来自 [CleanYourTV](https://github.com/Gathin23/cleanyourtv)。
