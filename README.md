![Ninja Gaiden II Recompiled](docs/images/banner.png)

# Ninja Gaiden II Recompiled · Nintendo Switch 版

这是基于 [ng2recomp](https://github.com/gamboozino/ng2recomp) 的《忍者龙剑传 II》非官方 Switch 移植版，使用 [Lazarus](https://github.com/VibePorter/Lazarus) 提供的 plume deko3d 后端。内部渲染 **960×540**，输出 **1280×720**，战斗目标 **60 FPS**。

**[下载 ng2-startup.nro](https://github.com/aniikiki/ng2recomp-nx/releases/latest/download/ng2-startup.nro)** · [版本说明](https://github.com/aniikiki/ng2recomp-nx/releases/latest) · [构建、测试与帧率日志](packaging/switch/README.md)

## 安装与更新

1. 将 `ng2-startup.nro` 放到 SD 卡的 `/switch/ng2-runtime/`。
2. 将自备的 Xbox 360 **World 版**（`544307D5`）完整解包到 `disc/`，把对应的 **Title Update 3** 补丁 `default.xexp` 放在原版 `default.xex` 旁边。
3. 通过应用接管模式进入 Homebrew Menu，启动 **NG2 Recompiled**。

```text
SD 卡/
└── switch/
    └── ng2-runtime/
        ├── ng2-startup.nro
        └── disc/
            ├── default.xex
            ├── default.xexp
            └── …其余原盘文件
```

**更新时只需替换 NRO**，保留 `disc/` 和 `userdata/`。发布包不含游戏原盘或更新文件。

Docker 回归已覆盖第一章开场战斗。Switch 真机的画面、音频和持续帧率仍待验证。

项目代码采用 [GPL-3.0-or-later](LICENSE)，第三方组件遵循[各自的许可](THIRD_PARTY.md)。本项目与 Koei Tecmo 及 Team NINJA 无关联。
