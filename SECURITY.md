# Trust and reporting

Run only applications you trust. The compatibility launcher shares host resources and does not reproduce Flatpak's security guarantees. PRoot path translation, user overrides and prompts cannot enforce isolation between hostile processes with the same UID. A prepared chroot or a private mount namespace alone does not provide a complete security boundary.

Use a private state directory, ordinary application credentials, trusted local sockets and a dedicated test profile. Do not expose personal documents or a real media bridge just to reproduce an issue. Never post device identifiers, pairing files, tokens, private keys, recordings or unredacted logs.

If a problem could expose data or privileges, use **Security → Report a vulnerability** on GitHub when available. Otherwise open an issue requesting a private contact channel without sensitive details. Include the affected commit, required host capabilities and observed impact in the private report.

仅运行可信应用。不要在公开 Issue 里上传设备标识、凭据、真实录屏、完整日志或可泄露数据的复现材料。若仓库暂未提供私密报告入口，请先用不含敏感细节的 Issue 联系维护者。
