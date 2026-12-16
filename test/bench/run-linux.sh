#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The WSL half of run.ps1: bench.rb under mise's Ruby 4.0.9 (the Ruby bench.rb's
# linux block uses), from this script's own directory. Arguments go to bench.rb.
exec "$HOME/.local/share/mise/installs/ruby/4.0.9/bin/ruby" "$(dirname "$(readlink -f "$0")")/bench.rb" linux "$@"
