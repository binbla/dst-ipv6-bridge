#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
mkdir -p dist
PROJECT_NAME=dst-ipv6-bridge

build_pair() {
    local platform="$1" compiler="$2" suffix="$3"
    local output="dist/$platform"
    rm -rf -- "$output"
    mkdir -p "$output"
    "$compiler" -std=c++17 -O2 -Wall -Wextra -pthread -DAPP_ROLE='"client"' src/mapper.cpp -o "$output/dst-client$suffix" "${@:4}"
    "$compiler" -std=c++17 -O2 -Wall -Wextra -pthread -DAPP_ROLE='"server"' src/mapper.cpp -o "$output/dst-server$suffix" "${@:4}"
    if command -v file >/dev/null 2>&1; then
        local expected_os expected_arch binary description
        case "$platform" in
            linux-amd64) expected_os='ELF 64-bit'; expected_arch='x86-64' ;;
            linux-arm64) expected_os='ELF 64-bit'; expected_arch='aarch64' ;;
            windows-amd64) expected_os='PE32+'; expected_arch='x86-64' ;;
            macos-amd64) expected_os='Mach-O 64-bit'; expected_arch='x86_64' ;;
            macos-arm64) expected_os='Mach-O 64-bit'; expected_arch='arm64' ;;
        esac
        for binary in "$output/dst-client$suffix" "$output/dst-server$suffix"; do
            description="$(file -b "$binary")"
            if [[ "$description" != *"$expected_os"* || "$description" != *"$expected_arch"* ]]; then
                echo "目标架构检查失败：$binary: $description" >&2
                exit 1
            fi
        done
    fi
    cp configs/dst-client.conf configs/dst-server.conf "$output/"
    cp README.md "$output/"
    if [[ "$platform" == macos-* ]]; then
        for role in client server; do
            cat > "$output/start-$role.command" <<EOF
#!/usr/bin/env bash
cd "\$(dirname "\$0")"
./dst-$role
status=\$?
if [[ \$status -ne 0 ]]; then read -r -p "启动失败，按回车关闭窗口..."; fi
exit \$status
EOF
            chmod +x "$output/start-$role.command"
        done
    elif [[ "$platform" == linux-* ]]; then
        for role in client server; do
            cat > "$output/start-$role.sh" <<EOF
#!/usr/bin/env bash
cd "\$(dirname "\$0")"
exec ./dst-$role
EOF
            chmod +x "$output/start-$role.sh"
        done
    fi
    if command -v zip >/dev/null 2>&1; then
        rm -f -- "dist/$PROJECT_NAME-$platform.zip"
        (cd "$output" && zip -q -r "../$PROJECT_NAME-$platform.zip" .)
    fi
    echo "已生成 $output"
}

require_command() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "缺少命令 $1；Arch Linux 可安装：sudo pacman -S --needed gcc aarch64-linux-gnu-gcc mingw-w64-gcc zip file" >&2
        exit 1
    fi
}

case "${1:-native}" in
    native)
        case "$(uname -s)-$(uname -m)" in
            Linux-x86_64) build_pair linux-amd64 "${CXX:-g++}" "" ;;
            Linux-aarch64) build_pair linux-arm64 "${CXX:-g++}" "" ;;
            Darwin-x86_64) build_pair macos-amd64 "${CXX:-clang++}" "" ;;
            Darwin-arm64) build_pair macos-arm64 "${CXX:-clang++}" "" ;;
            *) echo "不支持当前架构: $(uname -s)-$(uname -m)" >&2; exit 1 ;;
        esac
        ;;
    linux-arm64) build_pair linux-arm64 "${CXX:-aarch64-linux-gnu-g++}" "" ;;
    linux-amd64) build_pair linux-amd64 "${CXX:-g++}" "" ;;
    windows-amd64) build_pair windows-amd64 "${CXX:-x86_64-w64-mingw32-g++}" ".exe" -static -static-libgcc -static-libstdc++ -lws2_32 ;;
    release)
        if [[ "$(uname -s)-$(uname -m)" != Linux-x86_64 ]]; then
            echo "release 目标用于 x86_64 Linux；其他主机可调用对应平台目标或 GitHub Actions。" >&2
            exit 1
        fi
        for tool in g++ aarch64-linux-gnu-g++ x86_64-w64-mingw32-g++ zip file sha256sum; do
            require_command "$tool"
        done
        build_pair linux-amd64 g++ ""
        build_pair linux-arm64 aarch64-linux-gnu-g++ ""
        build_pair windows-amd64 x86_64-w64-mingw32-g++ ".exe" -static -static-libgcc -static-libstdc++ -lws2_32
        (cd dist && sha256sum "$PROJECT_NAME-linux-amd64.zip" "$PROJECT_NAME-linux-arm64.zip" "$PROJECT_NAME-windows-amd64.zip" > SHA256SUMS)
        echo "本机交叉编译完成；macOS Intel/Apple Silicon 由 GitHub Actions 的 macOS 构建机生成。"
        ;;
    macos-amd64|macos-arm64)
        echo "macOS 构建需要对应架构的 macOS 机器；请使用 GitHub Actions 发布工作流。" >&2
        exit 1
        ;;
    *) echo "用法: ./build.sh [native|release|linux-amd64|linux-arm64|windows-amd64]" >&2; exit 1 ;;
esac
