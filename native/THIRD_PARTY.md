# Native dependencies

- [LVGL v9.2.2](https://github.com/lvgl/lvgl/tree/v9.2.2), MIT. Its source checkout contains the complete LICENSE and bundled component notices, including tiny_ttf and QR support.
- [cJSON v1.7.18](https://github.com/DaveGamble/cJSON/tree/v1.7.18), MIT. LICENSE is retained next to its downloaded source.
- [Zig 0.14.1](https://ziglang.org/download/0.14.1/release-notes.html), MIT compiler, with bundled libc components. The static target uses musl; retain its notices when distributing builds.

The panel font is loaded from the user's existing device at runtime. It is not included in this project's distributed source or executable.
