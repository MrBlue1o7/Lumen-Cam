#!/usr/bin/env bash
set -euo pipefail

SERVER_URL="${SERVER_URL:-http://192.168.1.25:8765}"
INPUT_JPEG="${1:-sample-640x480.jpg}"
OUTPUT_JPEG="${2:-enhanced-sample.jpg}"
: "${ENHANCE_TOKEN:?Export ENHANCE_TOKEN before running this test}"
AUTH=(-H "X-Enhance-Token: $ENHANCE_TOKEN")
CURL=(curl --fail --silent --show-error "${AUTH[@]}")

if [[ ! -f "$INPUT_JPEG" ]]; then
  echo "Input JPEG not found: $INPUT_JPEG" >&2
  echo "Run: python3 scripts/make_sample.py" >&2
  exit 2
fi

submit() {
  "${CURL[@]}" -H 'Content-Type: image/jpeg' \
    --data-binary "@$INPUT_JPEG" \
    "$SERVER_URL/v1/jobs?provider=local-ncnn&scale=$1" \
    | python3 -c 'import json,sys; print(json.load(sys.stdin)["job_id"])'
}

poll() {
  local job_id=$1 started state
  started=$(date +%s)
  while true; do
    status_json=$("${CURL[@]}" "$SERVER_URL/v1/jobs/$job_id")
    state=$(python3 -c 'import json,sys; print(json.load(sys.stdin)["status"])' <<<"$status_json")
    case "$state" in
      done) return ;;
      failed)
        printf 'Job failed:\n%s\n' "$status_json" >&2
        exit 1
        ;;
    esac
    if (( $(date +%s) - started > 930 )); then
      printf 'Timed out waiting for job %s:\n%s\n' "$job_id" "$status_json" >&2
      exit 1
    fi
    sleep 2
  done
}

printf 'Health response:\n'
"${CURL[@]}" "$SERVER_URL/v1/health"
printf '\n\nSubmitting %s at 4x...\n' "$INPUT_JPEG"
job_4x=$(submit 4)
printf '4x job ID: %s\n' "$job_4x"
poll "$job_4x"
printf '\nCompleted 4x job status:\n%s\n' "$status_json"
"${CURL[@]}" "$SERVER_URL/v1/jobs/$job_4x/result" --output "$OUTPUT_JPEG"
printf 'Downloaded result: %s\n' "$OUTPUT_JPEG"
file "$OUTPUT_JPEG"
python3 - "$INPUT_JPEG" "$OUTPUT_JPEG" <<'PY'
import os
import sys
from PIL import Image

with Image.open(sys.argv[1]) as source:
    expected = (source.width * 4, source.height * 4)
with Image.open(sys.argv[2]) as result:
    if result.format != "JPEG" or result.size != expected:
        raise SystemExit(
            f"Expected a {expected[0]}x{expected[1]} JPEG, got "
            f"{result.format} {result.width}x{result.height}"
        )
    result.load()  # Decode the whole file, not just its header.
    print(f"Verified real JPEG, fully decoded, dimensions: {result.width}x{result.height}")
print(f"Result size: {os.path.getsize(sys.argv[2])} bytes")
PY

printf '\nRange-resume check:\n'
http_code=$("${CURL[@]}" -o /dev/null -w '%{http_code}' \
  -H 'Range: bytes=0-31' "$SERVER_URL/v1/jobs/$job_4x/result")
if [[ "$http_code" != "206" ]]; then
  printf 'Expected HTTP 206, got %s\n' "$http_code" >&2
  exit 1
fi
printf 'HTTP %s: passed\n' "$http_code"

printf '\nScale-aware cache checks (no second inference):\n'
job_2x=$(submit 2)
repeat_4x=$(submit 4)
python3 - "$job_4x" "$job_2x" "$repeat_4x" <<'PY'
import sys
job_4x, job_2x, repeat_4x = sys.argv[1:]
assert job_4x == repeat_4x, "same photo and scale did not reuse its job"
assert job_4x != job_2x, "2x incorrectly reused the 4x job"
print(f"Same 4x job reused ({repeat_4x}); separate 2x job created ({job_2x})")
PY

printf '\nM0 passed. Paste back the health response, 4x job JSON, and result details above.\n'
