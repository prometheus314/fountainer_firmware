# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
idf_component_register(
    SRCS "factory_config.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash)
