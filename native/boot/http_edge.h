#ifndef HTTP_EDGE_H
#define HTTP_EDGE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Load config.json (api_origin). Safe to call before http_edge_run. */
void http_edge_init(const char *root_dir);

/*
 * Bind+listen on 127.0.0.1:port, invoke on_ready (e.g. open WebView), then
 * block in accept loop. Returns on fatal error.
 */
int http_edge_run(int port, void (*on_ready)(int port, void *ud), void *ud);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_EDGE_H */
