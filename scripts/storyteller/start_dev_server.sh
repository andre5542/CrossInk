#!/bin/bash
# Start a local Storyteller dev server on :8001 unless one already answers.
# STORYTELLER_DIR: a Storyteller checkout with dependencies installed and all
# libraries/* built (see README.md). Needs Node 24 on PATH.
set -u
: "${STORYTELLER_DIR:?set STORYTELLER_DIR to your Storyteller checkout}"
if curl -s -o /dev/null --max-time 5 -X POST http://127.0.0.1:8001/api/v2/token; then exit 0; fi
cd "$STORYTELLER_DIR/applications/web" || exit 1
export NEXT_TELEMETRY_DISABLED=1 STORYTELLER_WORKER=worker.js STORYTELLER_FILE_WRITE_WORKER=fileWriteWorker.js PORT=8001
(nohup setsid npx --no-install next dev --turbo -p 8001 -H 0.0.0.0 >> /tmp/storyteller-dev.log 2>&1 < /dev/null &)
for _ in $(seq 1 60); do
  sleep 2
  curl -s -o /dev/null --max-time 5 -X POST http://127.0.0.1:8001/api/v2/token && break
done
# Compile the routes the tests use, so the first real request is not slow.
for p in /opds/v1 "/opds/v1/books?sort=createdAt&order=desc" /opds/v1/statuses "/opds/v1/search?query=x"; do
  curl -s -o /dev/null --max-time 200 -u "${STORYTELLER_USER:-reader}:${STORYTELLER_PASSWORD:-secret}" "http://127.0.0.1:8001$p"
done
echo "storyteller up (log: /tmp/storyteller-dev.log)"
