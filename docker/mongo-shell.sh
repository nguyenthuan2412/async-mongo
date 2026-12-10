#!/bin/sh
# Health checks: mongosh, or the legacy mongo shell of the MongoDB 4.4 image (which has no mongosh)
if command -v mongosh >/dev/null 2>&1; then exec mongosh "$@"; fi
exec mongo "$@"
