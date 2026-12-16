#!/usr/bin/env bash
# 开发启动：转调仓库根目录 start-ps5-client.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
exec "$ROOT/start-ps5-client.sh" "$@"
