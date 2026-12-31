// browser/main/imgsearch.h - host rotation and retries for image search
#pragma once
#include "net.h"
// Same contract as net_fetch(); rotates SearXNG hosts and broadens empty Commons queries
int imgsearch_fetch(const char *url, const char *post, net_resp_t *r);
