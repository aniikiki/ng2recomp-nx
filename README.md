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
            ├── dlc/           （可选，放原始 DLC 包）
            └── …其余原盘文件
```

**更新时只需替换 NRO**，保留 `disc/` 和 `userdata/`。发布包不含游戏原盘或更新文件。

## Switch 键位

| Switch 按键 | 战斗（默认 Type A） | 菜单 |
| --- | --- | --- |
| Y（左） | 轻攻击 | Xbox X 的功能，如查看武器详情 |
| X（上） | 重攻击 | Xbox Y 的功能，如查看招式表 |
| B（下） | 跳跃 | 返回 |
| A（右） | 手里剑或其他投射武器 | 确认 |

**Y + B** 使出风驱，**X + A** 发动忍法。按 **+** 打开装备菜单。若存档选择了 Type B，可在 **Options → Controller Settings → Button Layout** 切回 Type A。

## 帧率显示与 DLC

- 主菜单选 **Recomp Settings**，按 **A** 切换 **Show FPS**，按 **B** 返回。游戏中按 **−** 打开暂停菜单，再按 **X** 也能进入。开关保存在 `userdata/switch.toml`，左上角显示 FPS 和平均帧时间。
- 详细性能日志默认关闭。排查卡顿时，在 `ng2-startup.nro` 旁新建空文件 `/switch/ng2-runtime/perf.flag`，重新启动游戏。日志写入同目录下的 `logs/`。删除该文件并重启即可关闭，不影响 **Show FPS**。
- 采集一次可复用的第一章数据时，从新游戏开始，完整播放开场，首战打中敌人后继续约 30 秒再正常退出。保留这次的 `logs/ng2_*.log`，用于[后续 CPU 优化推算](packaging/switch/README.md#reusing-one-switch-capture)。
- 把自备的任务模式和服装原包放进 `disc/dlc/`，也可以保留 `544307D5/00000002/` 子目录。首次启动会自动安装到 `userdata/`。安装后主菜单可选 **Missions**，新游戏选完难度后可选服装。

项目代码采用 [GPL-3.0-or-later](LICENSE)，第三方组件遵循[各自的许可](THIRD_PARTY.md)。本项目与 Koei Tecmo 及 Team NINJA 无关联。
