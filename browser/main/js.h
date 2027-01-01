// browser/main/js.h - inline <script> execution (Duktape, heap in PSRAM, hard time limit)
#pragma once
#include "net.h"
// Runs the page's inline scripts and applies redirects, document.write and innerHTML to r->body
void js_process(net_resp_t *r);
