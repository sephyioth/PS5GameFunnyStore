/* GameFun Store edge: paths & defaults for PS5 localhost HTTP. */
#ifndef GAMEFUN_CONFIG_H
#define GAMEFUN_CONFIG_H

#ifndef GAMEFUN_HTTP_PORT
/* 避开旧边车残留端口（WebView 走 127.0.0.1 会撞上旧进程） */
#define GAMEFUN_HTTP_PORT 31103
#endif

/* Package root on device (www/, data/, config.json). */
#ifndef GAMEFUN_ROOT
#define GAMEFUN_ROOT "/data/homebrew/GameFunStore"
#endif

#ifndef GAMEFUN_DEFAULT_API_ORIGIN
#define GAMEFUN_DEFAULT_API_ORIGIN "http://127.0.0.1:5001"
#endif

#ifndef GAMEFUN_GATEWAY_SECRET
#define GAMEFUN_GATEWAY_SECRET "gamefun-local-gateway"
#endif

#endif /* GAMEFUN_CONFIG_H */
