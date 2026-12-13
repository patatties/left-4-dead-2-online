# Left 4 Dead 2 Online

A modernisation layer for Left 4 Dead 2, run through the TwoFly launcher.

This repository holds only our own mod files. It contains **no** game files: you need your own copy of Left 4 Dead 2 from Steam (AppID 550).

Status: early development, no playable release yet.

- Hooks and proxies only load when the game runs with `-insecure` (no VAC servers), which the launcher enforces.
- Settings, logs and cache are stored in `Documents\My Games\Left 4 Dead 2\`.