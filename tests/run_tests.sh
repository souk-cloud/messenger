#!/bin/bash
# 서버/프로토콜/파일 전송 통합 테스트 실행
cd "$(dirname "$0")/.." || exit 1
SERVER=${SERVER:-./server_bin}; CLI=${CLI:-./cli_client}
exec python3 tests/test_messenger.py "$SERVER" "$CLI"
