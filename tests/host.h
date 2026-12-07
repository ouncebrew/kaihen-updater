// SPDX-License-Identifier: GPL-2.0-only
// libnx's SHA-256 functions, for the host test.
#pragma once
#include <openssl/sha.h>

typedef SHA256_CTX Sha256Context;
#define sha256ContextCreate SHA256_Init
#define sha256ContextUpdate SHA256_Update
#define sha256ContextGetHash(context, hash) SHA256_Final(hash, context)
