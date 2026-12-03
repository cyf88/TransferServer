#!/bin/bash
# ============================================================================
# TransferServer ARM64(aarch64) 一键部署脚本（Docker 镜像方式）
#
# 用法（在本目录下执行）：
#   bash deploy-arm.sh            # 部署并启动（等价 up / start）
#   bash deploy-arm.sh up
#   bash deploy-arm.sh down       # 停止并删除容器（保留部署目录）
#   bash deploy-arm.sh stop       # 仅停止容器
#   bash deploy-arm.sh restart
#   bash deploy-arm.sh status
#   bash deploy-arm.sh logs
#
# 本目录自包含，整个 deploy-arm 目录拷到 ARM 主机即可离线部署：
#   transferserver-arm64.tar  ARM64 运行镜像（本地没有该镜像时自动导入）
#   config.ini                默认配置
#   certs/                    验签证书
#   sdk-arm64/                ARM64 SVAC 解码 SDK（libZXSvacDec.so 等）
#   remove-arm.sh             移除容器/镜像的辅助脚本
#
# 配置文件使用本目录下的 config.ini（修改端口等参数后重新执行 up 即生效）。
# 运行时目录由脚本顶部 RUN_DIR 指定（默认本目录下的 run-arm），用于存放
# TransferServer 二进制、config.ini（每次 up 从本目录同步）、certs、sdk；
# 分别挂载到容器的 /opt/transferserver 下。修改配置请编辑本目录 config.ini。
# 可用环境变量覆盖：HTTP_PORT（HTTP 端口）、SDK_DIR（指定其他 SDK 目录）、
#                   IMAGE（镜像名，默认 transferserver:arm64）
#
# 转发媒体端口由 /transfer/start 动态分配，无法预映射，所以使用 --network host。
#
# 说明：ARM SDK 中的 libSKFInterface.so / libXA_raspBerry64_*.so 用于 USB UKey
#       设备枚举，容器内缺少 libusb/udev 环境会导致解码时崩溃，因此本目录的
#       sdk-arm64 已剔除；如需 35114 UKey 能力，请自行放入并给容器加 --privileged
#       以及挂载 /dev/bus/usb。
# ============================================================================
set -e
cd "$(dirname "$0")"

IMAGE="${IMAGE:-transferserver:arm64}"
IMAGE_TAR="transferserver-arm64.tar"
RUN_DIR="$(pwd)/run-arm"
SDK_SRC="${SDK_DIR:-$(pwd)/sdk-arm64}"

# 配置文件：优先使用本目录下的 config.ini（修改后重新执行即生效）
CONFIG_FILE="$(pwd)/config.ini"
if [ ! -f "$CONFIG_FILE" ]; then
    CONFIG_FILE="$RUN_DIR/config.ini"
fi

# HTTP 端口：优先环境变量 HTTP_PORT，其次配置文件，最后默认 8080
PORT="${HTTP_PORT:-}"
if [ -z "$PORT" ] && [ -f "$CONFIG_FILE" ]; then
    PORT=$(grep -E '^[[:space:]]*http_port' "$CONFIG_FILE" 2>/dev/null | head -n1 | sed 's/.*=[[:space:]]*//')
fi
if [ -z "$PORT" ]; then
    PORT=8080
fi

case "${1:-up}" in
up | start)
    # 1. 镜像：本地没有就从离线包导入，不构建
    if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
        if [ -f "$IMAGE_TAR" ]; then
            echo "[deploy-arm] 导入离线镜像 $IMAGE_TAR"
            docker load -i "$IMAGE_TAR"
        else
            echo "[deploy-arm] 缺少镜像 $IMAGE，且找不到 $IMAGE_TAR"
            exit 1
        fi
    fi

    # 2. 准备部署目录
    if [ ! -f "$CONFIG_FILE" ]; then
        echo "[deploy-arm] 找不到配置文件 $CONFIG_FILE"
        exit 1
    fi
    mkdir -p "$RUN_DIR/certs" "$RUN_DIR/sdk"
    if [ -n "${HTTP_PORT:-}" ]; then
        sed -i "s/^http_port.*/http_port = ${PORT}/" "$CONFIG_FILE"
    fi
    # 同步配置到运行目录（run-arm 下可见），以本目录 config.ini 为准
    cp -f "$CONFIG_FILE" "$RUN_DIR/config.ini"
    echo "[deploy-arm] 配置文件：$CONFIG_FILE -> $RUN_DIR/config.ini（http_port=$PORT）"
    cp -n certs/*_sign.cer "$RUN_DIR/certs/" 2>/dev/null || true
    if [ -d "$SDK_SRC" ]; then
        cp -a "$SDK_SRC"/. "$RUN_DIR/sdk/"
        # 未提供 USB 安全模块时，清掉历史遗留的 SKF 库，避免解码时枚举 USB 崩溃
        if [ ! -f "$SDK_SRC/libSKFInterface.so" ]; then
            rm -f "$RUN_DIR/sdk/libSKFInterface.so" "$RUN_DIR/sdk/libXA_raspBerry64_20240808.so"
        fi
    else
        echo "[deploy-arm] 警告：未找到 SDK 目录 $SDK_SRC，SVAC 解码将不可用"
    fi

    # 二进制：run-arm 已有则保留（便于直接在主机替换）；否则使用本目录的
    # TransferServer-arm64，或从镜像中提取
    if [ ! -f "$RUN_DIR/TransferServer" ]; then
        if [ -f TransferServer-arm64 ]; then
            cp -f TransferServer-arm64 "$RUN_DIR/TransferServer"
        else
            echo "[deploy-arm] 从镜像提取 TransferServer 二进制"
            TMP_CT=$(docker create --entrypoint /bin/true "$IMAGE")
            docker cp "$TMP_CT:/opt/transferserver/TransferServer" "$RUN_DIR/TransferServer"
            docker rm -f "$TMP_CT" >/dev/null
        fi
    fi
    chmod +x "$RUN_DIR/TransferServer"

    # 3. 启动容器（host 网络，动态媒体端口）
    # 端口占用预检查：本容器未运行时，若端口已被其他进程占用则直接报错退出，
    # 避免先删除旧容器再因端口冲突启动失败。
    OLD_STATUS=$(docker inspect -f '{{.State.Status}}' transferserver 2>/dev/null || true)
    if [ "$OLD_STATUS" != "running" ]; then
        if command -v ss >/dev/null 2>&1 && ss -ltn 2>/dev/null | grep -q ":$PORT "; then
            echo "[deploy-arm] HTTP 端口 $PORT 已被占用："
            ss -ltnp 2>/dev/null | grep ":$PORT " || true
            echo "[deploy-arm] 请修改 $CONFIG_FILE 的 http_port，或使用 HTTP_PORT=其他端口 重新执行"
            exit 1
        fi
    fi

    docker rm -f transferserver >/dev/null 2>&1 || true
    docker run -d \
        --name transferserver \
        --network host \
        --restart unless-stopped \
        -e LD_LIBRARY_PATH=/opt/transferserver/sdk:/opt/transferserver/sdk/FRI \
        -v "$RUN_DIR/TransferServer:/opt/transferserver/TransferServer:ro" \
        -v "$RUN_DIR/config.ini:/opt/transferserver/config.ini:ro" \
        -v "$RUN_DIR/certs:/opt/transferserver/certs:ro" \
        -v "$RUN_DIR/sdk:/opt/transferserver/sdk:ro" \
        "$IMAGE"

    sleep 3
    # 启动失败（如端口被占用、配置错误）时打印日志并退出，避免误报部署成功
    if [ "$(docker inspect -f '{{.State.Status}}' transferserver 2>/dev/null)" != "running" ]; then
        echo "[deploy-arm] 容器未正常运行，最近日志："
        docker logs --tail 30 transferserver || true
        echo "[deploy-arm] 请检查 $CONFIG_FILE（如 http_port 是否被占用）后重试"
        exit 1
    fi
    docker ps --filter "name=^transferserver$" --format '{{.Names}}  {{.Status}}'
    curl -s "http://127.0.0.1:$PORT/transfer/status" || true
    echo
    echo "[deploy-arm] 完成，部署目录：$RUN_DIR"
    ;;
down)
    docker rm -f transferserver
    echo "[deploy-arm] 已停止并删除容器，部署目录保留：$RUN_DIR"
    ;;
stop)
    docker stop transferserver >/dev/null 2>&1 || true
    echo "[deploy-arm] 已停止"
    ;;
restart)
    docker restart transferserver
    echo "[deploy-arm] 已重启"
    ;;
status)
    docker ps -a --filter "name=^transferserver$"
    curl -s "http://127.0.0.1:$PORT/transfer/status" || true
    echo
    ;;
logs)
    docker logs -f --tail 100 transferserver
    ;;
*)
    echo "用法: bash deploy-arm.sh [up|down|stop|restart|status|logs]"
    exit 1
    ;;
esac
