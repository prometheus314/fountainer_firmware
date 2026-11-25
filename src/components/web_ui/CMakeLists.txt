# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Web UI: plain-HTTP maintenance page on port 80 (DOKU/WebUI.md) — heading,
# script textarea, Speichern/Aktivieren/Zuruecksetzen, Basic-Auth from the
# Web_* datapoints. web_pages_gen.c is produced from web/index.html by the
# PlatformIO pre-script tools/gen_web_pages.py (git-ignored like the other
# *_gen.c files). web_auth.c is pure and host-tested in test/host/web_ui/.
idf_component_register(
    SRCS "src/web_auth.c" "src/web_server.c" "src/web_pages_gen.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server esp_timer datapoints event_manager logging scripting
)
