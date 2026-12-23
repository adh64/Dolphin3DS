// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Platform glue for Dolphin's bundled mbedtls on the 3DS (see Common/CTR/mbedtls_config_3ds.h).
// Lives in the executable so the static link always resolves these symbols.

#include <cerrno>
#include <cstddef>
#include <mutex>

#include <3ds.h>
#include <sys/socket.h>

#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>

// MBEDTLS_ENTROPY_HARDWARE_ALT: the PS service's hardware RNG.
extern "C" int mbedtls_hardware_poll(void* data, unsigned char* output, size_t len, size_t* olen)
{
  static std::once_flag s_ps_init;
  static bool s_ps_ok = false;
  std::call_once(s_ps_init, [] { s_ps_ok = R_SUCCEEDED(psInit()); });

  *olen = 0;
  if (!s_ps_ok || R_FAILED(PS_GenerateRandomBytes(output, len)))
    return -1;
  *olen = len;
  return 0;
}

// Same semantics as mbedtls' net_sockets.c, on top of libctru's BSD sockets.
static int TranslateSocketError(bool sending)
{
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
    return sending ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_WANT_READ;
  if (errno == EPIPE || errno == ECONNRESET)
    return MBEDTLS_ERR_NET_CONN_RESET;
  return sending ? MBEDTLS_ERR_NET_SEND_FAILED : MBEDTLS_ERR_NET_RECV_FAILED;
}

extern "C" int mbedtls_net_send(void* ctx, const unsigned char* buf, size_t len)
{
  const int fd = static_cast<mbedtls_net_context*>(ctx)->fd;
  if (fd < 0)
    return MBEDTLS_ERR_NET_INVALID_CONTEXT;
  const ssize_t ret = send(fd, buf, len, 0);
  return ret < 0 ? TranslateSocketError(true) : static_cast<int>(ret);
}

extern "C" int mbedtls_net_recv(void* ctx, unsigned char* buf, size_t len)
{
  const int fd = static_cast<mbedtls_net_context*>(ctx)->fd;
  if (fd < 0)
    return MBEDTLS_ERR_NET_INVALID_CONTEXT;
  const ssize_t ret = recv(fd, buf, len, 0);
  return ret < 0 ? TranslateSocketError(false) : static_cast<int>(ret);
}
