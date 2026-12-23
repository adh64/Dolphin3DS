// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// BSD socket compatibility for the Nintendo 3DS.
//
// libctru exposes the system socket service (soc:U) through a small BSD-style API. It lacks a few
// constants that Dolphin's network code references. Where the 3DS has an equivalent we map to it;
// otherwise we provide the conventional BSD value so the code compiles and the call fails at run
// time (EINVAL/ENOPROTOOPT), exactly as on an OS that lacks the feature.

#pragma once

#ifdef __3DS__

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef POLLRDNORM
#define POLLRDNORM POLLIN
#endif
#ifndef POLLRDBAND
#define POLLRDBAND POLLPRI
#endif
#ifndef POLLWRNORM
#define POLLWRNORM POLLOUT
#endif
#ifndef POLLWRBAND
#define POLLWRBAND POLLOUT
#endif

#ifndef SO_SNDTIMEO
#define SO_SNDTIMEO 0x1005
#endif
#ifndef SO_RCVTIMEO
#define SO_RCVTIMEO 0x1006
#endif

#ifndef SOCK_RAW
#define SOCK_RAW 3
#endif
#ifndef IPPROTO_ICMP
#define IPPROTO_ICMP 1
#endif
#ifndef IPPROTO_IGMP
#define IPPROTO_IGMP 2
#endif
#ifndef IP_MULTICAST_IF
// Not supported by soc:U.
#define IP_MULTICAST_IF 0x7FFF
#endif

#endif  // __3DS__
