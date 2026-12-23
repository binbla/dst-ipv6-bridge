# DST IPv6 Bridge

> 饥荒联机版 IPv6 直连桥接工具，双端口 UDP/TCP 转发，支持 UDP over TCP 隧道。

项目提供服务端和客户端两个小程序，同时转发游戏常用的 `10999`、`10998` 端口；玩家进入游戏时仍使用 `c_connect("127.0.0.1")`。

## 先看这里：玩家和服主怎么用

### 1. 下载适合自己电脑的包

在本仓库的 **Releases** 页面下载对应压缩包，解压后不要只单独移动程序；配置文件与程序放在同一目录最方便。

| 系统 | 常见设备 | 压缩包名称 |
| --- | --- | --- |
| Windows x64 | 大多数 Intel / AMD Windows 电脑 | `dst-ipv6-bridge-windows-amd64.zip` |
| Linux x64 | Intel / AMD 服务器、电脑 | `dst-ipv6-bridge-linux-amd64.zip` |
| Linux ARM64 | ARM64 服务器、开发板 | `dst-ipv6-bridge-linux-arm64.zip` |

每个包都有 `dst-server` 和 `dst-client` 两个程序；Windows 程序以 `.exe` 结尾。

### 开服前检查 IPv6

服务端所在机器需要有**可从公网访问的 IPv6 地址**，也需要能**主动访问 IPv6 公网**。两项能力要分别检查：能访问外部网站，不代表外部玩家能连进来。服务器系统防火墙、路由器 IPv6 防火墙，以及云服务器的安全组（如有）都要放行实际使用的端口。默认双端口转发需放行 IPv6 **UDP 和 TCP 10999、10998**；启用 UDP over TCP 时，还需放行 IPv6 **TCP 11000**（或配置的 `udp_tunnel_port`）。如果修改了 `ports` 或 `protocol`，以实际配置为准。

快速检查：

1. **看本机地址。** Linux 运行 `ip -6 addr show scope global`；Windows 运行 `ipconfig`。确认网卡上有可路由的公网 IPv6 地址（通常以 `2` 或 `3` 开头）；`fe80:` 链路本地地址和 `fc`/`fd` 开头的私有地址不满足这一条件。
2. **测主动访问。** 在服务端运行 `curl -6 --noproxy '*' --max-time 10 https://api6.ipify.org`；Windows PowerShell 使用 `curl.exe -6 --noproxy "*" --max-time 10 https://api6.ipify.org`。能显示 IPv6 地址说明这次 HTTPS 请求经 IPv6 到达了外网；失败时检查 IPv6 默认路由、DNS 和运营商连接。
3. **测公网入站。** 启动 `dst-server` 后，用另一条具有 IPv6 的网络（例如朋友家宽）访问服主的域名或 IPv6。Linux 可用 `nc -6 -vz 6.kore.host 10999` 测试 **TCP**；Windows PowerShell 可用 `Test-NetConnection -ComputerName '2001:db8::1' -Port 10999`，把示例 IPv6 换成服主的公网地址。对另一个端口重复检查。UDP 没有可靠的通用“端口已开放”探测结果，需让玩家运行 `dst-client` 实际连接游戏验证；TCP 隧道启用时，还可用上述 TCP 命令检查 `11000`。

`dst-server` 显示的公网 IPv6 仅供参考；本机有地址、能主动联网、程序显示“已监听”，都不能单独证明公网入站可达。

### 2. 服主启动服务端

先启动饥荒联机版服务器，然后运行 `dst-server`。它默认接收 IPv6 上的 `10999`、`10998` 端口，并把流量转给服务器本机 `127.0.0.1` 的相同端口。窗口保持打开，就是映射正在运行。程序会尝试显示检测到的公网 IPv6；检测失败不会阻止映射启动。

### 3. 玩家启动客户端并进入游戏

运行 `dst-client`。默认目标域名是 **`6.kore.host`**。如果服主给你的域名不同，请先打开同目录的 `dst-client.conf`，把 `host=6.kore.host` 改成服主的域名或 IPv6 地址，再启动程序。一个客户端程序会同时处理两个游戏端口。

进入游戏后按 `~` 打开控制台，输入：

```lua
c_connect("127.0.0.1")
```

Windows 可双击 `.exe`；Linux 可在终端运行同目录的 `start-client.sh` / `start-server.sh`。关闭程序窗口即可停止映射。

### 如果 UDP 联机质量差

服主把 `dst-server.conf` 中的 `udp_tunnel_port=0` 改成 `udp_tunnel_port=11000`，重启服务端。需要隧道的玩家把 `dst-client.conf` 中的 `udp_transport=direct` 改成 `udp_transport=tcp`，确认 `udp_tunnel_port=11000`，再重启客户端。**游戏内连接命令不变。** 没有切换的玩家仍可使用普通 UDP 直连。

隧道使用服务端的 IPv6 **TCP 11000** 端口接收封装后的数据，再转发到本地游戏的 **UDP 10999/10998** 端口。这个 TCP 11000 是隧道入口，与游戏端口自身的 TCP 转发互不冲突。

## 常见问题

| 现象 | 先检查什么 |
| --- | --- |
| 提示端口已被占用 | 是否重复启动了客户端或服务端；同一台电脑上的其他程序是否占用对应端口。 |
| 客户端无法解析目标 | `host` 是否写对，域名是否有 AAAA 记录；也可以直接填写 IPv6 地址。 |
| 隧道模式一直重连 | 服务端是否已启用 `udp_tunnel_port`，双方端口号是否一致，服主提供的 IPv6 地址或域名是否正确。 |
| 服务端没显示公网 IPv6 | 地址检测是辅助提示；映射仍会启动，请检查本机是否确实有可用的 IPv6 地址。 |
| 隧道断线后游戏掉线 | 隧道会自动重连，但游戏服务器看到的 UDP 来源端口可能改变；必要时重新执行游戏内连接命令。 |

## 技术说明

### 转发路径

普通模式：

```text
游戏 → 127.0.0.1:10999/10998 → dst-client → IPv6 UDP/TCP → dst-server
     → 127.0.0.1:10999/10998 → 游戏服务器
```

UDP over TCP 模式只改变游戏 **UDP** 穿过公网的方式：

```text
游戏 UDP → dst-client → IPv6 TCP 隧道端口 → dst-server → 本地游戏 UDP
```

`--protocol udp|tcp|both` 控制游戏侧转发哪种协议，默认 `both`。`--udp-transport direct|tcp` 只控制客户端的游戏 UDP 走直连还是隧道，默认 `direct`。服务端启用隧道后仍保留普通 UDP 入口。每个本地 UDP 来源会话建立独立的 TCP 连接；隧道使用版本握手和长度前缀还原数据包边界，仅允许配置中的两个游戏端口，限制连接数、帧大小及待发队列。

客户端启动时解析目标域名的 AAAA 记录；新 UDP 会话和新 TCP 连接会按 `refresh_seconds` 重新解析。服务端的公网 IPv6 检测先尝试 UDP DNS，失败时尝试 TCP DNS，检测过程不阻塞端口监听。

**限制：** TCP 在丢包时必须重传，可能造成游戏数据等待；隧道断线重连也不能保证游戏会话无感恢复。当前隧道没有加密或身份验证，不应当作通用代理。选择模式时，以实际家宽下的游戏体验为准。

### 配置文件与命令行

程序默认读取**可执行文件同目录**的 `dst-client.conf` 或 `dst-server.conf`；`#` 开头的行是注释。没有配置文件也能按内置默认值运行。优先级是：**命令行 > 配置文件 > 内置默认值**。

客户端配置示例：

```ini
host=6.kore.host
listen_host=127.0.0.1
ports=10999,10998
protocol=both
udp_transport=direct
udp_tunnel_port=11000
refresh_seconds=60
udp_idle_seconds=120
```

服务端配置示例：

```ini
listen_host=::
target_host=127.0.0.1
ports=10999,10998
protocol=both
udp_tunnel_port=0
refresh_seconds=60
udp_idle_seconds=120
```

`listen_host=::` 表示服务端监听 IPv6 地址；`udp_tunnel_port=0` 表示服务端暂不开放 TCP 隧道。两个游戏端口和隧道端口不能相同。`udp_idle_seconds` 控制 UDP 来源会话的空闲清理时间。

命令行示例，完整参数见 `--help`：

```sh
./dst-client example.com
./dst-client --host example.com --ports 10999,10998 --protocol udp
./dst-client --udp-transport tcp --udp-tunnel-port 11000
./dst-server --target-host 127.0.0.1 --udp-tunnel-port 11000
./dst-client --config /path/to/client.conf
./dst-client --version
```

为方便沿用旧启动脚本，仍支持单路映射的 `-l`、`-r`、`-u`、`-t`：

```sh
./dst-client -l 127.0.0.1:10999 -r '[2001:db8::1]:10999' -u
./dst-server -l '[::]:10999' -r 127.0.0.1:10999 -u
./dst-client -l 127.0.0.1:12345 -r 127.0.0.1:54321 -t
```

`--log-level` 控制运行信息输出，`--sock-buf` 指定请求的 socket 缓冲区大小（KiB）。旧的 `--log-position` 和颜色参数可传入，但当前简明日志格式不输出源码位置或 ANSI 颜色。

### 在 Arch Linux 编译与打包

安装工具链后，在仓库根目录运行：

```sh
sudo pacman -S --needed gcc aarch64-linux-gnu-gcc mingw-w64-gcc zip file python
./build.sh release
# 等价入口：make release
```

`release` 一次生成 Linux x64、Linux ARM64、Windows x64 三套压缩包，并写入 `dist/SHA256SUMS`。只编译当前机器可运行的版本用 `./build.sh`；单独交叉编译用 `./build.sh linux-arm64` 或 `./build.sh windows-amd64`。交叉编译产物会检查文件格式，但不能在本机直接运行验证。Arch 本机产物可能依赖较新的 glibc；面向更多 Linux 发行版发布时，优先使用 GitHub Actions 的 Ubuntu 构建产物。

推送 `v` 开头的 Git 标签会通过 [`.github/workflows/release.yml`](.github/workflows/release.yml) 构建上述三个平台架构并发布 Release；手动运行工作流只生成构建产物。macOS 用户可下载源码，在本机运行 `./build.sh native` 编译。

### 功能与性能测试

```sh
make test                 # 功能正确性
make perf                 # 默认性能测试，写入 dist/performance.json
make verify               # 构建并运行两者
python3 tests/benchmark.py --duration 5 --workers 8 --payload 512 --json dist/performance.json
```

功能测试覆盖双端口 UDP/TCP、UDP over TCP、多玩家会话、错误帧、断线重连、配置覆盖及旧命令格式。性能测试比较直接访问回显服务、普通映射和 UDP over TCP 的往返量、延迟分位数与超时数；Linux 上还记录映射进程的 CPU 时间和内存。测试使用本机回环网络，**不代表公网联机性能**；`DST_BIN_DIR=/path/to/binaries` 可指定待测二进制目录。
