/*
 * GameFun Store · GNM native P0 skeleton (no webkit, no webview)
 *
 * 目标(P0 Go/No-Go 验证):
 *   1) 拿到独占 display surface(sceVideoOutOpen + RegisterBuffers)
 *   2) CPU 直写双缓冲 + SubmitFlip 呈现,覆盖 PS5 主页
 *   3) 手柄轮询,OPTIONS 退出回系统
 *
 * 说明:
 *   - P0 不走 GPU 绘制(sceGnm* command buffer 留给 P1),
 *     用 VideoOut 层的 CPU 清屏验证"独占显示权"这一一票否决项。
 *   - 所有 SCE 原型为本地手写声明(仓库惯例,SDK 不带 Sce 头)。
 *   - HOST_BUILD 无任何 SCE 调用,可在 macOS 上跑冒烟逻辑。
 *
 * 参考: shadPS4 的 libSceVideoOut 结构体布局(buffer_attribute / resolution)。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

#ifdef HOST_BUILD
#include <stdlib.h>
static unsigned long long rdtsc_fallback(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned long long)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
#else
#include <sys/mman.h>

/* ---------------- SCE declarations ---------------- */

typedef struct SceVideoOutBufferAttribute {
  uint32_t pixel_format;   /* SCE_VIDEO_OUT_PIXEL_FORMAT_* */
  int32_t  tiling_mode;    /* 0 = tile, 1 = linear */
  int32_t  aspect_ratio;   /* 0 = 16:9 */
  uint32_t width;
  uint32_t height;
  uint32_t pitch_in_pixel;
  uint32_t option;
  uint32_t reserved0;
  uint64_t reserved1;
} SceVideoOutBufferAttribute;

typedef struct SceVideoOutResolutionStatus {
  int32_t  full_width;
  int32_t  full_height;
  int32_t  pane_width;
  int32_t  pane_height;
  uint64_t refresh_rate;
  float    screen_size_in_inch;
  uint16_t flags;
  uint16_t reserved0;
  uint32_t reserved1[3];
} SceVideoOutResolutionStatus;

typedef struct SceVideoOutFlipStatus {
  uint64_t count;
  uint64_t process_time;
  uint64_t tsc;
  int64_t  flip_arg;
  uint64_t submit_tsc;
  uint64_t reserved0;
  int32_t  gc_queue_num;
  int32_t  flip_pending_num;
  int32_t  current_buffer;
  uint32_t reserved1;
} SceVideoOutFlipStatus;

typedef struct ScePadData {
  uint32_t buttons;
  uint8_t  lx, ly, rx, ry;
  uint8_t  analog_buttons_l2_r2[4];
  uint8_t  padding[4];
  uint8_t  connected;
  uint64_t timestamp;
  int32_t  counter;
  float    orientation[4];
  float    acceleration[3];
  float    angular_velocity[3];
  uint8_t  reserved1[16];
} ScePadData;  /* 只用到前 12 字节 + connected,保守留全 */

#define SCE_VIDEO_OUT_PIXEL_FORMAT_A8B8G8R8_SRGB  0x80002200u
#define SCE_VIDEO_OUT_PIXEL_FORMAT_A8R8G8B8_SRGB  0x80000000u
#define SCE_VIDEO_OUT_BUS_TYPE_MAIN 0
#define SCE_VIDEO_OUT_FLIP_MODE_VSYNC 1
#define SCE_VIDEO_OUT_FLIP_MODE_HSYNC 2

/* pad buttons 按位(标准 DualSense 布局) */
#define PAD_BUTTON_OPTIONS  (1u << 9)
#define PAD_BUTTON_CROSS    (1u << 2)
#define PAD_BUTTON_TRIANGLE (1u << 3)
#define PAD_BUTTON_UP       (1u << 4)
#define PAD_BUTTON_DOWN     (1u << 5)
#define PAD_BUTTON_LEFT     (1u << 6)
#define PAD_BUTTON_RIGHT    (1u << 7)

int  sceVideoOutOpen(int32_t user_id, int32_t bus_type, int32_t index, const void *param);
int  sceVideoOutClose(int32_t handle);
void sceVideoOutSetBufferAttribute(SceVideoOutBufferAttribute *attr, uint32_t format,
                                   uint32_t tiling, uint32_t aspect, uint32_t width,
                                   uint32_t height, uint32_t pitch);
int  sceVideoOutRegisterBuffers(int32_t handle, int32_t start_index, void *const *addresses,
                                int32_t num, const SceVideoOutBufferAttribute *attr);
int  sceVideoOutUnregisterBuffers(int32_t handle, int32_t start_index, int32_t num);
int  sceVideoOutSubmitFlip(int32_t handle, int32_t buffer_index, int32_t flip_mode, int64_t arg);
int  sceVideoOutGetFlipStatus(int32_t handle, SceVideoOutFlipStatus *status);
int  sceVideoOutGetResolutionStatus(int32_t handle, SceVideoOutResolutionStatus *status);
int  sceVideoOutWaitVblank(int32_t handle);
int  sceVideoOutSetFlipRate(int32_t handle, int32_t rate);

int  scePadOpen(int32_t user_id, int32_t type, int32_t index, void *param);
int  scePadClose(int32_t handle);
int  scePadRead(int32_t handle, ScePadData *data, int32_t num);

int  sceUserServiceGetInitialUser(int32_t *user_id);

/* kernel direct memory: 用于 framebuffer 的显存分配 */
int  sceKernelAllocateDirectMemory(uint64_t search_start, uint64_t search_end,
                                   uint64_t len, uint64_t alignment,
                                   int memory_type, uint64_t *phys_addr_out);
int  sceKernelMapDirectMemory(void **virt_out, uint64_t *len_out, int prot,
                              uint64_t offset, uint64_t alignment,
                              uint64_t phys_addr, uint64_t phys_len);
#endif /* !HOST_BUILD */

/* ---------------- config ---------------- */

#define FB_WIDTH      1920
#define FB_HEIGHT     1080
#define FB_DEPTH      4        /* 32bpp */
#define BUFFER_COUNT  2

#ifndef HOST_BUILD
static uint32_t g_fmt = SCE_VIDEO_OUT_PIXEL_FORMAT_A8B8G8R8_SRGB;
#endif

static unsigned long long frame_count(void) {
#ifdef HOST_BUILD
  return rdtsc_fallback();
#else
  unsigned int lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((unsigned long long)hi << 32) | lo;
#endif
}

#ifndef HOST_BUILD
/* 独占显示层初始化: 失败返回 -1 */
static int video_init(int32_t *out_handle, uint8_t **out_fb, int *out_user) {
  int32_t user_id = 0;
  if (sceUserServiceGetInitialUser(&user_id) != 0 || user_id < 0) {
    fprintf(stderr, "[gnm] WARN initial user unavailable, continue with 0\n");
    user_id = 0;
  }
  *out_user = user_id;

  int32_t h = sceVideoOutOpen(user_id, SCE_VIDEO_OUT_BUS_TYPE_MAIN, 0, NULL);
  if (h < 0) {
    fprintf(stderr, "[gnm] FAIL sceVideoOutOpen rc=%d (no display privilege)\n", h);
    return -1;
  }

  SceVideoOutResolutionStatus res;
  memset(&res, 0, sizeof(res));
  if (sceVideoOutGetResolutionStatus(h, &res) == 0) {
    fprintf(stderr, "[gnm] display %dx%d pane %dx%d rate=%llu\n", res.full_width,
            res.full_height, res.pane_width, res.pane_height,
            (unsigned long long)res.refresh_rate);
  }

  /* 双缓冲: 直接内存按 2M 对齐,总 1920*1080*4*2 ≈ 16.5MB */
  uint64_t total = (uint64_t)FB_WIDTH * FB_HEIGHT * FB_DEPTH * BUFFER_COUNT;
  uint64_t aligned = (total + 0x1FFFFF) & ~0x1FFFFFull;

  uint64_t phys = 0;
  /* memory_type 3 = GPU 可写(Onion/GPU 通用), P0 CPU 写也需要它 */
  if (sceKernelAllocateDirectMemory(0, 0xFFFFFFFFFFFF0000ull, aligned, 0x200000, 3, &phys) != 0) {
    fprintf(stderr, "[gnm] FAIL allocate direct memory\n");
    sceVideoOutClose(h);
    return -1;
  }

  void *base = NULL;
  uint64_t mapped = 0;
  if (sceKernelMapDirectMemory(&base, &mapped, 0x03 /* RW */, 0, 0x200000, phys, aligned) != 0) {
    fprintf(stderr, "[gnm] FAIL map direct memory\n");
    sceVideoOutClose(h);
    return -1;
  }
  memset(base, 0, (size_t)aligned);

  SceVideoOutBufferAttribute attr;
  sceVideoOutSetBufferAttribute(&attr, g_fmt, 1 /* linear */, 0 /* 16:9 */,
                                FB_WIDTH, FB_HEIGHT, FB_WIDTH /* pitch=pixels */);

  void *addrs[BUFFER_COUNT];
  for (int i = 0; i < BUFFER_COUNT; i++) {
    addrs[i] = (uint8_t *)base + (size_t)i * FB_WIDTH * FB_HEIGHT * FB_DEPTH;
  }

  if (sceVideoOutRegisterBuffers(h, 0, addrs, BUFFER_COUNT, &attr) < 0) {
    fprintf(stderr, "[gnm] FAIL register buffers (tile/linear mismatch?)\n");
    sceVideoOutClose(h);
    return -1;
  }

  sceVideoOutSetFlipRate(h, 0 /* 60Hz */);
  *out_handle = h;
  *out_fb = (uint8_t *)base;
  return 0;
}
#endif /* !HOST_BUILD */

#ifndef HOST_BUILD
static void pad_init(int *handle, int user_id) {
  *handle = scePadOpen(user_id, 0, 0, NULL);
  if (*handle < 0) fprintf(stderr, "[gnm] WARN scePadOpen rc=%d\n", *handle);
}

typedef struct Rgba { uint8_t r, g, b, a; } Rgba;

/* CPU 清屏。A8B8G8R8: 字节序 R,G,B,A(小端即 0xAABBGGRR) */
static void fill_buffer(uint8_t *fb, Rgba c) {
  uint32_t px = (uint32_t)c.a << 24 | (uint32_t)c.b << 16 | (uint32_t)c.g << 8 | c.r;
  size_t total = (size_t)FB_WIDTH * FB_HEIGHT;
  uint32_t *p = (uint32_t *)fb;
  for (size_t i = 0; i < total; i++) p[i] = px;
}

/* 简单呼吸灯测试图案: 验证 frame loop 真的在跑 */
static void draw_test_pattern(uint8_t *fb, unsigned long long tsc) {
  int phase = (int)((tsc / 300000000ull) % 2);
  fill_buffer(fb, phase ? (Rgba){0x1a, 0x1f, 0x2e, 0xff} : (Rgba){0x2e, 0x25, 0x1a, 0xff});
  /* 左上角十字,确认像素布局/翻页正确 */
  for (int y = 40; y < 80; y++)
    for (int x = 40; x < 240; x++)
      ((uint32_t *)fb)[y * FB_WIDTH + x] = 0xffd0d0d0u;
  for (int y = 40; y < 240; y++)
    for (int x = 40; x < 80; x++)
      ((uint32_t *)fb)[y * FB_WIDTH + x] = 0xffd0d0d0u;
}
#endif /* !HOST_BUILD */

int main(int argc, char **argv) {
  (void)argc; (void)argv;
  printf("[GameFun GNM P0] start, target %dx%d %dbuf\n", FB_WIDTH, FB_HEIGHT, BUFFER_COUNT);

#ifdef HOST_BUILD
  printf("[GameFun GNM P0] HOST_BUILD: logic smoke only, no display\n");
  /* 宿主模式验证代码路径不死循环/不崩溃 */
  for (int i = 0; i < 3; i++) {
    printf("  frame %d tsc=%llu\n", i, frame_count());
    usleep(16000);
  }
  printf("[GameFun GNM P0] HOST ok\n");
  return 0;
#else
  int32_t vh = -1;
  uint8_t *fb = NULL;
  int user_id = 0;

  if (video_init(&vh, &fb, &user_id) < 0) {
    fprintf(stderr, "[GameFun GNM P0] NO-GO: cannot take display surface\n");
    return 1;
  }
  printf("[GameFun GNM P0] display OK handle=%d\n", vh);

  int pad = -1;
  pad_init(&pad, user_id);

  int cur = 0;
  unsigned long long last_status = frame_count();
  unsigned long long frames = 0;

  /* 主循环: 独占全屏,翻页呈现 */
  while (1) {
    ScePadData pd;
    memset(&pd, 0, sizeof(pd));
    if (pad >= 0 && scePadRead(pad, &pd, 1) > 0) {
      if (pd.connected && (pd.buttons & PAD_BUTTON_OPTIONS)) {
        printf("[GameFun GNM P0] OPTIONS pressed, exiting\n");
        break;
      }
      if (pd.connected && (pd.buttons & PAD_BUTTON_CROSS)) {
        /* X: 校准按钮位,亮红一帧(用于排查 button bit 定义错) */
        fill_buffer(fb + (size_t)cur * FB_WIDTH * FB_HEIGHT * FB_DEPTH, (Rgba){0x80, 0x20, 0x20, 0xff});
        goto present;
      }
    }

    draw_test_pattern(fb + (size_t)cur * FB_WIDTH * FB_HEIGHT * FB_DEPTH, frame_count());

  present:
    sceVideoOutSubmitFlip(vh, cur, SCE_VIDEO_OUT_FLIP_MODE_VSYNC, 0);
    cur = (cur + 1) % BUFFER_COUNT;

    /* 等上一帧 flip 完成,避免 CPU 写到正在显示的 buffer */
    SceVideoOutFlipStatus fs;
    memset(&fs, 0, sizeof(fs));
    sceVideoOutGetFlipStatus(vh, &fs);
    while (fs.flip_pending_num > 0) {
      sceVideoOutWaitVblank(vh);
      sceVideoOutGetFlipStatus(vh, &fs);
    }

    frames++;
    if (frame_count() - last_status > 3000000000ull) {
      printf("[GameFun GNM P0] frames=%llu pending=%d cur=%d\n",
             (unsigned long long)frames, fs.flip_pending_num, cur);
      last_status = frame_count();
    }
  }

  if (pad >= 0) scePadClose(pad);
  sceVideoOutUnregisterBuffers(vh, 0, BUFFER_COUNT);
  sceVideoOutClose(vh);
  printf("[GameFun GNM P0] exit clean\n");
  return 0;
#endif
}
