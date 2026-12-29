# 更新日志

## [1.0.3] - 2026-12-29

### 中文

- 新增基于 GitHub Release (`latest.json`) 与系统代理的静默自动更新机制：首次启动及每 4 小时后台检查，使用系统原生 `WinHTTP` 与 `BCrypt` 完成下载及 SHA-256 校验，常态界面零增量，仅在下载中或就绪时按需显示进度与升级按钮；可写目录后台预替换，不点重启也可在下次启动时静默生效，只读目录按需 UAC 提权替换。
- 对标 Windows 11 原生 `DevicesFlowUI.dll` 重构快捷键状态机：改用无状态修饰键实时查询，支持 `Win+Shift+P` 反向循环、硬件投屏键（`Win+Ctrl+Shift+F21` / `F22`）、菜单内单按 `P` / `Shift+P` 切换以及钩子级 `Esc` / `Win+Backspace` / 方向键 / `Tab` / `Enter` / `Space` 拦截。
- 彻底修复低级键盘钩子线程阻塞、锁屏/桌面切换/休眠唤醒导致的 `Win` 键粘连问题，以及菜单鼠标点击错位、失焦残留、单屏切模式长时间阻塞等 13 项稳定性缺陷。
- 设置页新增“退出程序”按钮，隐藏托盘图标后也可随时完整退出。

### English

- Added silent auto-update via GitHub Releases (`latest.json`) with automatic system proxy support using native `WinHTTP` and `BCrypt` SHA-256 verification. Checks only on startup and every 4 hours, keeps the idle UI clean, surfaces progress/upgrade actions on demand, pre-stages updates in place for silent next-launch activation in writable directories, and prompts for UAC only on click for read-only directories.
- Refactored shortcut handling to match Windows 11 native `DevicesFlowUI.dll` semantics with stateless live modifier checks, `Win+Shift+P` reverse cycling, hardware projection keys, bare `P`/`Shift+P` menu cycling, and hook-level key swallowing for `Esc`/`Win+Backspace`/navigation keys.
- Fixed 13 stability issues including dedicated keyboard hook pumping, session/desktop/power-resume state resets against sticky `Win` keys, menu click/focus edge cases, and single-display topology switch timeouts.
- Added an explicit Exit button in the Settings window.

## [1.0.2] - 2026-10-31

### 中文

- 修复 Win 键释放状态偶发残留时，单独按 `P` 误打开自定义菜单的问题。
- 提高投屏菜单悬停背景的对比度，在发白的显示器上也能看清。
- 鼠标悬停状态按菜单所在屏幕隔离；鼠标在哪个屏幕的菜单上，只有该菜单项变灰。
- 使用 Win+P 键盘切换时，两个屏幕的选中项保持同步。
- 发布包新增本更新日志文件。

### English

- Prevent a stale Win key state from opening the custom menu when `P` is pressed alone.
- Increase the projection menu hover contrast for washed-out displays.
- Keep mouse hover local to the menu on the display under the pointer.
- Keep both menus synchronized when selection changes through Win+P.
- Include this changelog in the release package.

## [1.0.1] - 2026-10-19

- Added the tray icon visibility setting and improved the settings and projection menus.
