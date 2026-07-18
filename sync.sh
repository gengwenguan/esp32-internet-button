#!/usr/bin/env bash
# 将本项目同步到远端工作目录。
#
# 用法：
#   ./sync.sh

set -euo pipefail

REMOTE_USER="root"
REMOTE_HOST="2409:8a1e:7a56:b330:72c9:12ff:fe1c:2f67"
REMOTE_DIR="/mnt/c/work/esp32-internet-button"

LOCAL_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# IPv6 字面量（含 ':'）无法直接放进 rsync 的 user@host:path 语法，也无法作为
# ssh 的 hostname 直接 resolve（macOS 自带 openrsync/ssh 都不认 [ipv6] 方括号写法，
# 会报 "Could not resolve hostname [2409..."）。
#
# 解法："不含冒号的占位别名 + ssh -o HostName=<真实地址> 注入"：
#   - rsync/ssh 看到的 host 是别名 sync6，里头没有冒号，不会被错拆；
#   - 真正要连的 IPv6 地址通过 ssh 的 -o HostName= 解析。
# 这套写法在 IPv4 / IPv6 / 域名下都成立（IPv4 时别名就是地址本身、注入项为空）。
if [[ "${REMOTE_HOST}" == *:* ]]; then
    SSH_TARGET="sync6"                       # 不含冒号的占位别名
    SSH_HOST_OPT="-o HostName=${REMOTE_HOST}" # ssh 据此连真实 IPv6
else
    SSH_TARGET="${REMOTE_HOST}"
    SSH_HOST_OPT=""
fi

GREEN='\033[0;32m'
NC='\033[0m'

log() {
    echo -e "${GREEN}[sync]${NC} $*"
}

log "rsync ${LOCAL_DIR}/ -> ${REMOTE_USER}@${REMOTE_HOST}:${REMOTE_DIR}/"

rsync -avz --delete \
    --exclude='.git/' \
    --exclude='.vscode/' \
    --exclude='.idea/' \
    --exclude='build/' \
    --exclude='managed_components/' \
    --exclude='.cache/' \
    --exclude='compile_commands.json' \
    --exclude='dependencies.lock.tmp' \
    --exclude='*.o' \
    --exclude='*.obj' \
    --exclude='*.d' \
    --exclude='*.elf' \
    --exclude='*.bin' \
    --exclude='*.map' \
    --exclude='*.log' \
    -e "ssh -o StrictHostKeyChecking=no ${SSH_HOST_OPT}" \
    "${LOCAL_DIR}/" "${REMOTE_USER}@${SSH_TARGET}:${REMOTE_DIR}/"

log "sync complete"
