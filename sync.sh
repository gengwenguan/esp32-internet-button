#!/usr/bin/env bash
# 将本项目同步到远端工作目录。
#
# 用法：
#   ./sync.sh

set -euo pipefail

REMOTE_USER="root"
REMOTE_HOST="192.168.1.10"
REMOTE_DIR="/mnt/d/work/esp32-internet-button"

LOCAL_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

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
    -e "ssh -o StrictHostKeyChecking=no" \
    "${LOCAL_DIR}/" "${REMOTE_USER}@${REMOTE_HOST}:${REMOTE_DIR}/"

log "sync complete"
