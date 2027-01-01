// browser/main/js.c
// Not a browser engine: ES5 only, no layout, no external scripts, a small stand-in DOM.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "duktape.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "js.h"
#include "url.h"

#define HEAP_MAX   (1024 * 1024)
#define TIME_US    1500000
#define SCRIPT_MAX (96 * 1024)

static int64_t deadline;
static size_t used;
static int requests;
static net_resp_t *page;
static SemaphoreHandle_t done;

int js_timeout(void *udata) { (void)udata; return cancel_load || esp_timer_get_time() > deadline; }

static void *js_alloc(void *u, duk_size_t n) {
    if (!n || used + n > HEAP_MAX) return NULL;
    size_t *p = heap_caps_malloc(n + 8, MALLOC_CAP_SPIRAM);
    if (!p) return NULL;
    p[0] = n;
    used += n;
    return (char *)p + 8;
}
static void js_free(void *u, void *ptr) {
    if (!ptr) return;
    size_t *p = (size_t *)((char *)ptr - 8);
    used -= p[0];
    free(p);
}
static void *js_realloc(void *u, void *ptr, duk_size_t n) {
    if (!ptr) return js_alloc(u, n);
    if (!n) { js_free(u, ptr); return NULL; }
    void *q = js_alloc(u, n);
    if (!q) return NULL;
    size_t old = *(size_t *)((char *)ptr - 8);
    memcpy(q, ptr, old < n ? old : n);
    js_free(u, ptr);
    return q;
}
static void fatal(void *u, const char *msg) { abort(); }

// __http(method, url, body) -> [status, text]; used by fetch and XMLHttpRequest
static duk_ret_t n_http(duk_context *ctx) {
    const char *method = duk_safe_to_string(ctx, 0), *ref = duk_safe_to_string(ctx, 1);
    const char *body = duk_is_string(ctx, 2) ? duk_get_string(ctx, 2) : "";
    char *url = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
    net_resp_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    int status = 0;
    duk_push_array(ctx);
    if (url && r && requests++ < 4 && !cancel_load && url_resolve(page->url, ref, url, URL_MAX) && !strstr(url, ".invalid/")) {
        int64_t t = esp_timer_get_time();
        net_timeout_ms = 5000;
        int ok = net_fetch_raw(url, strcasecmp(method, "POST") ? NULL : body, r);
        net_timeout_ms = 0;
        deadline += esp_timer_get_time() - t;           // waiting for the network is not script time
        if (ok) {
            status = r->status;
            duk_push_lstring(ctx, r->body, r->len > 128 * 1024 ? 128 * 1024 : r->len);
            duk_put_prop_index(ctx, -2, 1);
            free(r->body);
        }
    }
    duk_push_int(ctx, status);
    duk_put_prop_index(ctx, -2, 0);
    free(url);
    free(r);
    return 1;
}
static duk_ret_t n_has(duk_context *ctx) {              // is there an element with this id?
    const char *id = duk_safe_to_string(ctx, 0);
    char a[80], b[80];
    snprintf(a, sizeof(a), "id=\"%.64s\"", id);
    snprintf(b, sizeof(b), "id='%.64s'", id);
    duk_push_boolean(ctx, strstr(page->body, a) || strstr(page->body, b));
    return 1;
}

static const char PRELUDE[] =
"var window=this,self=this,top=this,parent=this,__loc='',__out='',__els={},__q=[];\n"
"function __E(t,i){this.tagName=String(t).toUpperCase();this.id=i||'';this.children=[];this.style={};this.attrs={};"
"this.innerHTML='';this.textContent='';this.value='';this.className='';"
"this.classList={add:function(){},remove:function(){},toggle:function(){},contains:function(){return false}};}\n"
"__E.prototype={setAttribute:function(k,v){this.attrs[k]=String(v)},getAttribute:function(k){return k in this.attrs?this.attrs[k]:null},"
"appendChild:function(c){this.children.push(c);if(c&&c.textContent)this.textContent+=c.textContent;return c},"
"addEventListener:function(){},removeEventListener:function(){},remove:function(){},submit:function(){},focus:function(){}};\n"
"function __on(e,f){if((e=='load'||e=='DOMContentLoaded')&&typeof f=='function')__q.push(f)}\n"
"var document={cookie:'',referrer:'',readyState:'loading',title:'',body:new __E('body'),head:new __E('head'),"
"documentElement:new __E('html'),"
"getElementById:function(i){if(__els[i])return __els[i];return __has(i)?(__els[i]=new __E('div',i)):null},"
"querySelector:function(s){if(s.charAt(0)=='#')return this.getElementById(s.slice(1));return s=='body'?this.body:s=='head'?this.head:null},"
"querySelectorAll:function(){return []},getElementsByTagName:function(){return []},getElementsByClassName:function(){return []},"
"createElement:function(t){return new __E(t)},createTextNode:function(s){var e=new __E('#text');e.textContent=String(s);return e},"
"write:function(s){__out+=s},writeln:function(s){__out+=s+'\\n'},addEventListener:__on};\n"
"var navigator={userAgent:'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36',"
"language:'en-US',languages:['en-US','en'],cookieEnabled:false,platform:'Linux x86_64'};\n"
"var __m=/^(https?:)\\/\\/([^\\/?#]*)([^?#]*)(\\?[^#]*)?(#.*)?/.exec(__url)||[];\n"
"var __l={protocol:__m[1]||'',host:__m[2]||'',hostname:(__m[2]||'').split(':')[0],pathname:__m[3]||'/',search:__m[4]||'',"
"hash:__m[5]||'',origin:(__m[1]||'')+'//'+(__m[2]||''),replace:function(u){__loc=String(u)},assign:function(u){__loc=String(u)},"
"reload:function(){},toString:function(){return __url}};\n"
"Object.defineProperty(__l,'href',{get:function(){return __url},set:function(u){__loc=String(u)}});\n"
"Object.defineProperty(this,'location',{get:function(){return __l},set:function(u){__loc=String(u)}});\n"
"Object.defineProperty(document,'location',{get:function(){return __l},set:function(u){__loc=String(u)}});\n"
"var addEventListener=__on;function setTimeout(f){if(typeof f=='function'&&__q.length<32)__q.push(f);return __q.length}\n"
"function setInterval(){return 0}function clearTimeout(){}function clearInterval(){}\n"
"var console={log:function(){},warn:function(){},error:function(){},info:function(){}};\n"
"function URLSearchParams(s){var a=this.a=[];String(s||'').replace(/^\\?/,'').split('&').forEach(function(p){if(!p)return;"
"var i=p.indexOf('=');function d(x){return decodeURIComponent(x.replace(/\\+/g,' '))}a.push(i<0?[d(p),'']:[d(p.slice(0,i)),d(p.slice(i+1))])})}\n"
"URLSearchParams.prototype={get:function(k){for(var i=0;i<this.a.length;i++)if(this.a[i][0]==k)return this.a[i][1];return null},"
"has:function(k){return this.get(k)!==null},append:function(k,v){this.a.push([k,String(v)])},"
"set:function(k,v){this.a=this.a.filter(function(p){return p[0]!=k});this.append(k,v)},"
"toString:function(){return this.a.map(function(p){return encodeURIComponent(p[0])+'='+encodeURIComponent(p[1])}).join('&')}};\n"
"function XMLHttpRequest(){this.readyState=0;this.status=0;this.responseText=''}\n"
"XMLHttpRequest.prototype={open:function(m,u){this.m=m;this.u=u;this.readyState=1},setRequestHeader:function(){},"
"send:function(b){var r=__http(this.m,this.u,b);this.status=r[0];this.responseText=this.response=r[1]||'';this.readyState=4;"
"if(this.onreadystatechange)this.onreadystatechange();if(this.onload)this.onload()}};\n"
"function __P(v){return {then:function(f){var x=f?f(v):v;return x&&x.then?x:__P(x)},'catch':function(){return this}}}\n"
"var Promise=function(f){var v;f(function(x){v=x},function(){});return __P(v)};Promise.resolve=__P;\n"
"var localStorage=(function(){var d={};return{getItem:function(k){return k in d?d[k]:null},setItem:function(k,v){d[k]=String(v)},"
"removeItem:function(k){delete d[k]},clear:function(){d={}}}})(),sessionStorage=localStorage;\n"
"var history={pushState:function(){},replaceState:function(){},back:function(){},length:1};document.forms=[];\n"
"var __b='ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';\n"
"function btoa(s){var o='',i=0;for(;i<s.length;i+=3){var n=s.charCodeAt(i)<<16|(s.charCodeAt(i+1)||0)<<8|(s.charCodeAt(i+2)||0);"
"o+=__b[n>>18&63]+__b[n>>12&63]+(i+1<s.length?__b[n>>6&63]:'=')+(i+2<s.length?__b[n&63]:'=')}return o}\n"
"function atob(s){var o='',n=0,k=0,i=0;s=String(s).replace(/[=\\s]/g,'');for(;i<s.length;i++){n=n<<6|__b.indexOf(s[i]);k+=6;"
"if(k>=8){k-=8;o+=String.fromCharCode(n>>k&255)}}return o}\n"
"document.body.appendChild=function(c){var t=c&&(c.innerHTML||c.textContent);if(t)__out+='<'+c.tagName.toLowerCase()+'>'+t+'</'+c.tagName.toLowerCase()+'>';return c};\n"
"function fetch(u,o){var r=__http(o&&o.method||'GET',u,o&&o.body),t=r[1]||'';return __P({ok:r[0]>=200&&r[0]<300,status:r[0],"
"text:function(){return __P(t)},json:function(){return __P(JSON.parse(t))}})}\n";

static const char EPILOGUE[] =
"(function(){for(var i=0;i<__q.length&&i<32;i++){try{__q[i]()}catch(e){}}"
"if(typeof window.onload=='function'){try{window.onload()}catch(e){}}})()";

// Inserts add right after position at. Frees nothing on failure.
static void splice(net_resp_t *r, size_t at, const char *add) {
    size_t n = strlen(add);
    if (!n || r->len + n > 768 * 1024) return;
    char *b = heap_caps_malloc(r->len + n + 1, MALLOC_CAP_SPIRAM);
    if (!b) return;
    memcpy(b, r->body, at);
    memcpy(b + at, add, n);
    memcpy(b + at + n, r->body + at, r->len - at + 1);
    free(r->body);
    r->body = b;
    r->len += n;
}

static void redirect(duk_context *ctx, net_resp_t *r, const char *to) {
    char *url = heap_caps_malloc(URL_MAX, MALLOC_CAP_SPIRAM);
    char *html = heap_caps_malloc(URL_MAX * 2, MALLOC_CAP_SPIRAM);
    if (url && html && url_resolve(r->url, to, url, URL_MAX) && strcmp(url, r->url) &&
        !strstr(url, ".invalid/") && !strchr(url, '"') && !strncmp(url, "http", 4)) {
        snprintf(html, URL_MAX * 2, "<meta http-equiv=\"refresh\" content=\"0;url=%s\"><p>Redirecting...</p>", url);
        free(r->body);
        r->body = html;
        r->len = strlen(html);
        html = NULL;
    }
    free(url);
    free(html);
}

static void run_scripts(net_resp_t *r) {
    used = 0;
    requests = 0;
    duk_context *ctx = duk_create_heap(js_alloc, js_realloc, js_free, NULL, fatal);
    if (!ctx) return;
    deadline = esp_timer_get_time() + TIME_US;
    duk_push_c_function(ctx, n_http, 3); duk_put_global_string(ctx, "__http");
    duk_push_c_function(ctx, n_has, 1);  duk_put_global_string(ctx, "__has");
    duk_push_string(ctx, r->url);        duk_put_global_string(ctx, "__url");
    if (duk_peval_string(ctx, PRELUDE)) { duk_destroy_heap(ctx); return; }
    duk_pop(ctx);
    size_t total = 0;
    // offsets, not pointers: a script may make net requests, but the body is only replaced afterwards
    for (const char *p = r->body; !js_timeout(NULL) && (p = strcasestr(p, "<script")) != NULL;) {
        const char *s = strchr(p, '>'), *e = s ? strcasestr(s, "</script") : NULL;
        if (!e) break;
        size_t head = (size_t)(s - p);
        char attrs[200];
        snprintf(attrs, sizeof(attrs), "%.*s", (int)(head < 199 ? head : 199), p);
        const char *type = strcasestr(attrs, "type=");
        int js = !strcasestr(attrs, "src=") && (!type || strcasestr(type, "javascript"));
        size_t n = (size_t)(e - s - 1);
        if (js && n && total + n <= SCRIPT_MAX) {
            total += n;
            duk_peval_lstring_noresult(ctx, s + 1, n);      // errors in one script do not stop the next
        }
        p = e;
    }
    duk_peval_string_noresult(ctx, EPILOGUE);
    duk_get_global_string(ctx, "__loc");
    const char *loc = duk_safe_to_string(ctx, -1);
    if (*loc) redirect(ctx, r, loc);
    else {
        // innerHTML / textContent that scripts gave to empty elements
        if (!duk_peval_string(ctx, "(function(){var a=[];for(var k in __els){var e=__els[k],v=e.innerHTML||e.textContent;"
                                   "if(v&&/^[\\w-]+$/.test(k))a.push(k,String(v))}return a})()")) {
            duk_size_t n = duk_get_length(ctx, -1);
            for (duk_uarridx_t i = 0; i + 1 < n && i < 32; i += 2) {
                duk_get_prop_index(ctx, -1, i);
                duk_get_prop_index(ctx, -2, i + 1);
                char key[80];
                snprintf(key, sizeof(key), "id=\"%.64s\"", duk_safe_to_string(ctx, -2));
                const char *at = strstr(r->body, key);
                if (!at) {                              // single-quoted attribute
                    key[3] = '\'';
                    key[strlen(key) - 1] = '\'';
                    at = strstr(r->body, key);
                }
                const char *gt = at ? strchr(at, '>') : NULL;
                if (gt && !strncmp(gt + 1 + strspn(gt + 1, " \r\n\t"), "</", 2))
                    splice(r, (size_t)(gt + 1 - r->body), duk_safe_to_string(ctx, -1));
                duk_pop_2(ctx);
            }
        }
        duk_pop(ctx);
        duk_get_global_string(ctx, "__out");
        const char *end = strcasestr(r->body, "</body");
        splice(r, end ? (size_t)(end - r->body) : r->len, duk_safe_to_string(ctx, -1));
    }
    duk_destroy_heap(ctx);
}

static void task(void *arg) {
    run_scripts(page);
    xSemaphoreGive(done);
    vTaskSuspend(NULL);                                 // the caller deletes it: its stack is in PSRAM
}

void js_process(net_resp_t *r) {
    // Wikipedia and Flickr already work well without scripts: leave them alone
    if (!r->body || !r->len || strncmp(r->type, "text/html", 9) || strstr(r->url, ".invalid/") ||
        strstr(r->url, "wikipedia.org") || strstr(r->url, "flickr.com") || strstr(r->url, "google.com") || !strcasestr(r->body, "<script")) return;
    if (!done) done = xSemaphoreCreateBinary();
    if (!done) return;
    page = r;
    TaskHandle_t t;
    if (xTaskCreatePinnedToCoreWithCaps(task, "js", 48 * 1024, NULL, 1, &t, 1, MALLOC_CAP_SPIRAM) != pdPASS) return;
    xSemaphoreTake(done, portMAX_DELAY);
    while (eTaskGetState(t) != eSuspended) vTaskDelay(1);
    vTaskDeleteWithCaps(t);
}
