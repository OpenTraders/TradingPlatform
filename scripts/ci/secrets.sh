#!/usr/bin/env bash
# CI job "secrets": gitleaks over the full git history (needs full history; a normal clone has it).
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
cd "${TP_ROOT}"
gitleaks git --redact --verbose --exit-code 1 --config .gitleaks.toml --no-banner .
log "secrets OK"
