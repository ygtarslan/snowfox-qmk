// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
typedef enum connection_host_t {
    CONNECTION_HOST_AUTO,
    CONNECTION_HOST_NONE,
    CONNECTION_HOST_USB,
    CONNECTION_HOST_BLUETOOTH,
    CONNECTION_HOST_2P4GHZ
} connection_host_t;
connection_host_t connection_get_host(void);
