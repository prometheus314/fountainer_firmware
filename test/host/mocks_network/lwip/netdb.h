// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: lwIP resolver replaced by a scripted fake (mock_net.h), so
 * no test ever touches the real network. */
#pragma once
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

int  mock_getaddrinfo(const char *node, const char *service,
                      const struct addrinfo *hints, struct addrinfo **res);
void mock_freeaddrinfo(struct addrinfo *res);

#define getaddrinfo  mock_getaddrinfo
#define freeaddrinfo mock_freeaddrinfo
