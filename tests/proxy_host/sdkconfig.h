#pragma once
#define CONFIG_MC_PROXY_ENABLE 1
#define CONFIG_MC_PROXY_CLIENT_IPV4 "127.0.0.1"
extern int fixture_proxy_port;
#define CONFIG_MC_PROXY_PORT fixture_proxy_port
#define CONFIG_MC_PROXY_ACCOUNT 1
#define CONFIG_MC_MAX_FRAME_LENGTH 1048576
