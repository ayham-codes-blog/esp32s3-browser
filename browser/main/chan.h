// browser/main/chan.h - 4chan boards and threads through the read-only JSON API (a.4cdn.org)
#pragma once
#include "net.h"
// 1 if url is a board or thread page and *r was filled
int chan_fetch(const char *url, net_resp_t *r);
