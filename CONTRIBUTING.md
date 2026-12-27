# Contributing to Flatpak on Android

English and Chinese reports are both welcome. We are most interested in failures that affect a class of applications, such as a missing portal method or a renderer selection error. A report about one app is a useful starting point.

## Start small

- [Report an app or device issue](https://github.com/OneFeiFan/flatpak-on-android/issues/new?template=compatibility.md). Share the first relevant error, a minimal reproducer and what you expected. The first failure is usually more useful than a full device log.
- Try a different Linux distribution, GPU or Android host. Report the outer session, inner backend and which host services were present. Mark synthetic data and mock services as such.
- Improve a setup instruction that required a guess. Keep the English and Chinese entry points in sync.

## Build and send a patch

Fork the repository, create a topic branch and follow the [build guide](guide/build.md). Keep changes focused. Prefer a capability check to a device name. Optional integrations must fail gracefully when absent and must never invent a successful grant. Do not run applications as root.

| Change | Relevant starting point under `src/` or the indicated folder |
| --- | --- |
| Launch, paths and process lifetime | `native-launch.cc`, `bwrap-shim.cc`, `native-broker.cc`, `native-rootfs.cc` |
| Applications, overrides and graphics | `native-desktop.cc`, `native-policy.hh`, `native-gpu.hh` |
| Desktop portals and file access | `native-portal.cc`, `native-portal-*.inc`, `native-document-portal.inc` |
| Audio, capture and optional Android bridge | `native-audio.hh`, `linux-x11-stream.c`, `../media-android/` |

Choose a check that covers the change. The [build guide](guide/build.md) lists dependencies and test scopes. Use a disposable profile for integration tests. Keep credentials, app data, captured media and generated artifacts out of commits. For changes to permissions, show a denial case too.

After staging all intended files, update the explicit source list if paths changed. Review the list before committing.

```sh
git ls-files | LC_ALL=C sort > packaging/source-files.txt
git add packaging/source-files.txt
python3 -B tests/check-docs.py
make native-source
git diff --cached --check
```

In a pull request, include the observed result, any untested paths and instructions to reproduce it. Please contribute only work you can provide under the [MIT license](LICENSE).

## 中文协作

欢迎用中文提交 Issue 和 PR。优先附上应用 ID、版本、外层环境、内层后端、第一处报错与最短复现步骤。请删去序列号、IP、配对码和个人路径。涉及授权的改动请同时验证拒绝路径，涉及可选服务时说明服务不可用的行为。新增或移动文件后，请按上面的命令更新源码清单。

## Publishing your own fork

The small project site uses plain HTML in `docs/` and needs no build step. For a fork, change the GitHub and Pages URLs in both README files, the site, sitemap, issue links and `tests/check-docs.py` before enabling Pages. Check the canonical and language links against the deployed address.

The hexadecimal text file in `docs/` is a public [IndexNow ownership proof](https://www.indexnow.org/documentation) scoped to the project site. Remove it from a fork or generate your own proof for your own site. Pull requests and the native build do not send indexing requests.
