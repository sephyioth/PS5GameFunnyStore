#ifndef STORE_EMBED_H
#define STORE_EMBED_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 把内嵌 www 释放到 root_dir：stamp 变化时覆盖 www/；config.json 仅在缺失时写入。
 * 返回 0 成功；无内嵌数据或格式错误返回 -1。
 */
int store_embed_extract(const char *root_dir);

/*
 * 在嵌入式 blob 中查找相对路径（如 "www/index.html"）。
 * 返回 0 成功，设置 *data、*size；路径不存在返回 -1。
 * 指针指向 ELF .rodata，生命周期与进程相同，无需 free。
 */
int store_embed_find(const char *rel_path, const unsigned char **data, size_t *size);

/* 当前 ELF 内嵌 stamp（生命周期与进程相同，勿 free）。失败返回空串。 */
const char *store_embed_stamp(void);

#ifdef __cplusplus
}
#endif

#endif /* STORE_EMBED_H */
