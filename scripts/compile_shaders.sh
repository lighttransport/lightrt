#!/usr/bin/env bash
# Regenerate the checked-in SPIR-V headers: see vk/shaders/compile_shaders.sh.
exec bash "$(dirname "${BASH_SOURCE[0]}")/../vk/shaders/compile_shaders.sh" "$@"
