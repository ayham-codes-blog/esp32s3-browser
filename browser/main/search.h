// browser/main/search.h - plain title / link / snippet results when a search engine refuses us
#pragma once
#include "net.h"
// url is the blocked search (with q=). Replaces *r. Returns 1 if a results page was made.
int search_results(const char *url, net_resp_t *r);
