# SN2LAN（SN2Loader 插件版）

把《深海迷航 2》的联机数据通道换成普通 UDP 直连，作为
[SN2Loader](https://github.com/tc1911/sn2-loader) 的插件运行。

- 不再自带代理 DLL / MinHook / 控制台窗口：钩子走 loader 的钩子管理器，命令走
  游戏内 `~` 控制台。
- 谁点「创建多人游戏」谁就是主机：`StaticLoadClass` 被替换成 `UIpNetDriver`，
  监听 UDP 7777；加入时在控制台输入 `join 主机IP:7777`。
- 所有玩家都需要装 SN2Loader + 本插件，并处于同一游戏版本 / 同一插件版本。

## 安装

1. 安装 [SN2Loader](https://github.com/tc1911/sn2-loader)（`dwmapi.dll` 放进
   `Subnautica2/Binaries/Win64/`）。
2. 把本仓库的 `mod.json` 和 `sn2-lan.dll` 放进：

   ```
   Subnautica2/Binaries/Win64/mods/sn2-lan/
       mod.json
       sn2-lan.dll
       sn2lan.ini     (可选)
   ```

3. 启动游戏，等主菜单完全出现。控制台里 `status` 应显示 `hooks: installed`。

## 使用

主机：点「创建多人游戏」进存档，把 **UDP 7777**（游戏数据）和 **TCP 7777**
（握手）映射到公网，把地址告诉朋友。

客户端：控制台输入

```
join 118.190.134.70:7777
```

端口不写则用 `control_port`（默认 7777）。

控制台命令：

| 命令 | 作用 |
|---|---|
| `join <ip[:port]>` | 握手并加入主机 |
| `status` | 模式、握手监听、房间状态、玩家数、身份、钩子、流量 |
| `port <n>` | 改握手端口（两侧一致） |
| `sn2lan` | 插件版本与模式 |
| `help` | 全部命令（含 loader 内置命令） |

> 首次进图客户端要编译着色器，可能超过引擎 60 秒超时被踢回大厅；再 `join`
> 一次即可（第二次快很多）。

## 配置

`mods/sn2-lan/sn2lan.ini`（缺行用默认值；也可用环境变量 `SN2LAN_CONFIG`
指向别处）：

```ini
enabled = true
force_ip_driver = 1      ; 1 = UIpNetDriver 直连（UDP 7777）；0 = EOS 隧道
control_port = 7777      ; IP 模式 TCP 握手端口
is_host = 0              ; 1 = 不装客户端进图钩子
bind_port = 28015        ; EOS 隧道本地端口
host =                   ; EOS 隧道主机地址
host_port = 28015
auto_connect =           ; 启动后自动进图地址，如 1.2.3.4:7777（IP 模式可用）
auto_connect_delay = 20  ; 0-600 秒
login_options =          ; 手动指定登录串，空则自动抓日志
mtu = 1400               ; 隧道分片大小
debug = false            ; 详细日志
```

`force_ip_driver = 0` 时走 EOS P2P 隧道：保留官方邀请流程，只替换数据面。

## 与独立版的区别

| | 独立版 | 插件版 |
|---|---|---|
| 入口 | 自带 `dwmapi.dll` 代理 | loader 代理 |
| 钩子 | 自己的 MinHook | `Sn2Api.hook_install` |
| 控制台 | 独立控制台窗口 | 游戏内 `~` shell |
| 日志 | `sn2lan.log` | `logs/loader.log`（带 `[sn2-lan]`） |
| 配置 | DLL 同目录 `config.ini` | 插件目录 `sn2lan.ini` |

## 构建

需要 MinGW-w64（UCRT）+ CMake ≥ 3.20 + SN2Loader 的工具链文件：

```sh
cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/path/to/Subnautica2_Loader/cmake/mingw-ucrt.cmake
cmake --build build
ctest --test-dir build --output-on-failure     # 协议单测
```

产物 `build/sn2-lan.dll`。

`sdk/` 是 SN2Loader 的公开头文件副本（MIT），随 loader 的 ABI 更新。

## 已知限制

- 需要同一构建（当前 `0.2.0.2-142521`）；插件内的钩子前导码不匹配会拒绝启动。
- IP 模式下 EOS 语音不可用；没有专用服务器，主机退出即断线。
- 只支持 IPv4。
- 仅供与同意使用 mod 的玩家联机，注意游戏 ToS 风险。

## 许可

MIT，见 [LICENSE](LICENSE)。
