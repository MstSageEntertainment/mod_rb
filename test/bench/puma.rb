# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Puma config for the benchmark (setups C and P; bench.rb passes it with -C).
# Threads, bind and environment come from the command line; this file only
# sets keep-alive to
# match every httpd of the benchmark (MaxKeepAliveRequests 0, unlimited).
# Puma 8.1.3's default is 999 (lib/puma/configuration.rb:158; dsl.rb:1566-1580,
# which suggests Float::INFINITY for this case); enforced at response.rb:157.
max_keep_alive Float::INFINITY
