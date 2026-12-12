#include <unistd.h>
#include <gccore.h>
#include <ogc/usb.h>
#include <wiiuse/wpad.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include "serif_font.h"

#define WACOM_VID        0x056A
#define CTE440_PID       0x0015
#define WACOM_EP_IN      0x81
#define WACOM_MAX_X      10208.0f
#define WACOM_MAX_Y      7424.0f

/*
 * Aspect note (read this before changing VIRT_W):
 *
 *   virtual(854x480) -> ortho viewport(640x480 EFB) -> XFB(640x480)
 *                    -> VI viWidth=720 -> TV
 *
 * On a 16:9 display the horizontal chain is
 *   (640/854) * (720/640) * (853.3/720) = 1.000
 * and vertical is 1.0, so constant-radius shapes render round.
 * This correctness DEPENDS on the TV being set to 16:9.
 * On a 4:3 TV setting the final factor becomes 640/720 = 0.888
 * and everything squashes horizontally by ~25%.
 *
 * If you need 4:3-safe geometry, set VIRT_W=640, viWidth=640,
 * and rescale every HUD coordinate in this file by 640/854.
 */
#define VIRT_W           854.0f
#define VIRT_H           480.0f
#define TEX_W            640
#define TEX_H            480
#define MAX_POINTS       4096

struct StrokePoint { float x, y; u8 width, r, g, b; bool penDown; };
struct TabletState {
    bool connected, proximity, tip, eraser, btn1, btn2, padBack, padFwd;
    u8 prevPadMask;
    s32 wheelTotal;
    s8 lastWheelStep;
    u16 x, y, pressure;
    u8 raw[8];
};

static TabletState g_tab = {};
static StrokePoint g_points[MAX_POINTS];
static int g_pointCount = 0;
static volatile bool g_clearReq = false;
static volatile bool g_undoReq = false;
static volatile bool g_bakeReq = false;   // now volatile, matches the other req flags
static bool g_strokeStarted = false;
static volatile bool g_penActive = false;
static mutex_t g_pointsMutex = LWP_MUTEX_NULL;
static float g_brushScale = 1.0f;

static lwp_t g_usbThread = LWP_THREAD_NULL;
static volatile bool g_usbRunning = false;
static s32 g_wacomFd = -1;

static void *xfb[2] = {NULL, NULL};
static u32 fbIndex = 0;
static GXRModeObj *rmode = NULL;

static u8 *g_canvasBuf = NULL;
static u8 *g_undoBuf   = NULL;
static u32 g_texSize   = 0;
static GXTexObj g_canvasTexObj;
static bool g_canvasInitDone = false;

static bool InitWacom(s32 *outFd) {
    usb_device_entry devs[16];
    u8 count = 0;
    if (USB_GetDeviceList(devs, 16, USB_CLASS_HID, &count) < 0) return false;
    for (u8 i = 0; i < count; i++) {
        if (devs[i].vid == WACOM_VID && devs[i].pid == CTE440_PID) {
            s32 fd = 0;
            if (USB_OpenDevice(devs[i].device_id, WACOM_VID, CTE440_PID, &fd) >= 0) {
                u8 *feat = (u8 *)memalign(32, 32);
                memset(feat, 0, 32);
                feat[0] = 0x02; feat[1] = 0x02;
                DCFlushRange(feat, 32);
                USB_WriteCtrlMsg(fd, 0x21, 0x09, 0x0302, 0, 2, feat);
                free(feat);
                *outFd = fd;
                return true;
            }
        }
    }
    return false;
}

static void ParseGraphire4(const u8 *b) {
    if (b[0] != 0x02) return;               // guard first...
    memcpy(g_tab.raw, b, 8);                // ...then snapshot for HUD

    g_tab.proximity = (b[1] & 0x80) != 0;
    g_tab.eraser    = ((b[1] >> 3) & 0x07) != 0x02;
    g_tab.btn2      = (b[1] & 0x04) != 0;
    g_tab.btn1      = (b[1] & 0x02) != 0;
    g_tab.tip       = (b[1] & 0x01) != 0;

    g_tab.x         = b[2] | (b[3] << 8);
    g_tab.y         = b[4] | (b[5] << 8);
    g_tab.pressure  = g_tab.proximity ? (b[6] | ((b[7] & 0x01) << 8)) : 0;

    u8 curMask = (b[7] >> 6) & 0x03;
    u8 rising  = curMask & ~g_tab.prevPadMask;
    g_tab.prevPadMask = curMask;
    g_tab.padBack = (curMask & 0x01) != 0;
    g_tab.padFwd  = (curMask & 0x02) != 0;

    if (rising & 0x01) g_clearReq = true;
    if (rising & 0x02) g_undoReq = true;

    s8 wheelDelta = 0;
    u8 wbits = (b[7] >> 3) & 0x07;
    if (wbits == 0x01) wheelDelta = 1;
    else if (wbits == 0x07) wheelDelta = -1;

    if (wheelDelta != 0) {                  // sticky: only update on real detent
        g_tab.lastWheelStep = wheelDelta;
        g_tab.wheelTotal += wheelDelta;
        g_brushScale += wheelDelta * 0.15f;
        if (g_brushScale < 0.25f) g_brushScale = 0.25f;
        if (g_brushScale > 4.0f)  g_brushScale = 4.0f;
    }

    LWP_MutexLock(g_pointsMutex);
    g_penActive = (g_tab.proximity && g_tab.tip);
    if (g_penActive) {
        if (g_pointCount < MAX_POINTS) {
            u8 w = (u8)(6 + ((g_tab.pressure * 42) / 511) * g_brushScale);
            if (w > 48) w = 48;
            StrokePoint pt = {(g_tab.x / WACOM_MAX_X) * VIRT_W, (g_tab.y / WACOM_MAX_Y) * VIRT_H, w, 120, 255, 150, true};
            if (g_tab.eraser) { pt.r = 25; pt.g = 28; pt.b = 36; }
            else if (g_tab.btn1) { pt.r = 255; pt.g = 90; pt.b = 110; }
            else if (g_tab.btn2) { pt.r = 90; pt.g = 220; pt.b = 255; }
            g_points[g_pointCount++] = pt;
        }
        if (g_pointCount >= MAX_POINTS - 2) g_bakeReq = true;
    } else if (g_pointCount > 0) {
        g_bakeReq = true;
    }
    LWP_MutexUnlock(g_pointsMutex);
}

static void *UsbPollThread(void *arg) {
    u8 *intrBuf = (u8 *)memalign(32, 32);
    while (g_usbRunning) {
        if (!g_tab.connected) {
            if (InitWacom(&g_wacomFd)) g_tab.connected = true;
            else usleep(50000);
        } else {
            memset(intrBuf, 0, 32);
            DCInvalidateRange(intrBuf, 32);
            s32 ret = USB_ReadIntrMsg(g_wacomFd, WACOM_EP_IN, 8, intrBuf);
            if (ret >= 8) ParseGraphire4(intrBuf);
            else if (ret < 0 && ret != -7004) {
                USB_CloseDevice(&g_wacomFd);
                g_wacomFd = -1;
                g_tab.connected = false;
            }
        }
    }
    free(intrBuf);
    return NULL;
}

static void SetColorVtxFmt() {
    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GX_SetNumChans(1);
    GX_SetNumTexGens(0);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
}

static void DrawQuad(float x, float y, float w, float h, u8 r, u8 g, u8 b, u8 a) {
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    GX_Position2f32(x, y); GX_Color4u8(r, g, b, a);
    GX_Position2f32(x + w, y); GX_Color4u8(r, g, b, a);
    GX_Position2f32(x + w, y + h); GX_Color4u8(r, g, b, a);
    GX_Position2f32(x, y + h); GX_Color4u8(r, g, b, a);
    GX_End();
}

static void DrawCanvasTexture() {
    GX_InvalidateTexAll();
    GX_LoadTexObj(&g_canvasTexObj, GX_TEXMAP0);
    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_POS, GX_POS_XY, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
    GX_SetNumChans(0);
    GX_SetNumTexGens(1);
    GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
    GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);

    GX_Begin(GX_QUADS, GX_VTXFMT1, 4);
    GX_Position2f32(0.0f,   0.0f);   GX_TexCoord2f32(0.0f, 0.0f);
    GX_Position2f32(VIRT_W, 0.0f);   GX_TexCoord2f32(1.0f, 0.0f);
    GX_Position2f32(VIRT_W, VIRT_H); GX_TexCoord2f32(1.0f, 1.0f);
    GX_Position2f32(0.0f,   VIRT_H); GX_TexCoord2f32(0.0f, 1.0f);
    GX_End();

    SetColorVtxFmt();
}

static void BakeEfbToCanvas() {
    GX_DrawDone();
    GX_SetTexCopySrc(0, 0, TEX_W, TEX_H);
    GX_SetTexCopyDst(TEX_W, TEX_H, GX_TF_RGBA8, GX_FALSE);
    GX_CopyTex(g_canvasBuf, GX_FALSE);
    GX_PixModeSync();
    DCInvalidateRange(g_canvasBuf, g_texSize);
}

static void DrawCircle(float cx, float cy, float r, u8 red, u8 grn, u8 blu, u8 alp) {
    const int SEGS = 16;
    GX_Begin(GX_TRIANGLEFAN, GX_VTXFMT0, SEGS + 2);
    GX_Position2f32(cx, cy); GX_Color4u8(red, grn, blu, alp);
    for (int i = 0; i <= SEGS; i++) {
        float a = (i * 2.0f * 3.14159265f) / SEGS;
        GX_Position2f32(cx + cosf(a) * r, cy + sinf(a) * r);
        GX_Color4u8(red, grn, blu, alp);
    }
    GX_End();
}

static void DrawSegment(float x0, float y0, float r0, float x1, float y1, float r1, u8 r, u8 g, u8 b) {
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.1f) return;
    float nx = -dy / len, ny = dx / len;
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    GX_Position2f32(x0 + nx * r0, y0 + ny * r0); GX_Color4u8(r, g, b, 255);
    GX_Position2f32(x1 + nx * r1, y1 + ny * r1); GX_Color4u8(r, g, b, 255);
    GX_Position2f32(x1 - nx * r1, y1 - ny * r1); GX_Color4u8(r, g, b, 255);
    GX_Position2f32(x0 - nx * r0, y0 - ny * r0); GX_Color4u8(r, g, b, 255);
    GX_End();
}

static void DrawText(float x, float y, float scale, u8 r, u8 g, u8 b, const char *str) {
    float cx = x, s = scale * 0.56f;
    while (*str) {
        unsigned char c = (unsigned char)(*str++);
        if (c >= 32 && c <= 126) {
            const TtfGlyph &gl = TTF_GLYPHS[c - 32];
            const u8 *src = &TTF_BLOB[gl.offset];
            for (int row = 0; row < gl.h; row++) {
                for (int col = 0; col < gl.w; col++) {
                    u8 a = src[row * gl.w + col];
                    if (a > 14) {
                        float gx = cx + (gl.xoff + col) * s, gy = y + (gl.yoff + row) * s;
                        DrawQuad(gx + 1.0f, gy + 1.0f, s, s, 8, 10, 14, a);
                        DrawQuad(gx, gy, s, s, r, g, b, a);
                    }
                }
            }
            cx += gl.adv * s;
        }
    }
}

static void InitVideo() {
    VIDEO_Init();
    rmode = VIDEO_GetPreferredMode(NULL);
    rmode->fbWidth   = 640;
    rmode->viWidth   = 720;
    rmode->viXOrigin = 0;

    xfb[0] = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    xfb[1] = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb[fbIndex]);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    if (rmode->viTVMode & VI_NON_INTERLACE) VIDEO_WaitVSync();

    void *gp_fifo = memalign(32, 256 * 1024);
    memset(gp_fifo, 0, 256 * 1024);
    GX_Init(gp_fifo, 256 * 1024);
    GX_SetCopyClear((GXColor){25, 28, 36, 255}, 0x00FFFFFF);
    GX_SetViewport(0, 0, rmode->fbWidth, rmode->efbHeight, 0, 1);
    GX_SetDispCopyYScale((f32)rmode->xfbHeight / (f32)rmode->efbHeight);
    GX_SetScissor(0, 0, rmode->fbWidth, rmode->efbHeight);
    GX_SetDispCopySrc(0, 0, rmode->fbWidth, rmode->efbHeight);
    GX_SetDispCopyDst(rmode->fbWidth, rmode->xfbHeight);
    GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE, rmode->vfilter);
    GX_SetFieldMode(rmode->field_rendering, ((rmode->viHeight == 2 * rmode->xfbHeight) ? GX_ENABLE : GX_DISABLE));
    GX_SetCullMode(GX_CULL_NONE);
    GX_SetDispCopyGamma(GX_GM_1_0);

    Mtx44 ortho; guOrtho(ortho, 0, VIRT_H, 0, VIRT_W, 0, 300); GX_LoadProjectionMtx(ortho, GX_ORTHOGRAPHIC);
    Mtx mv; guMtxIdentity(mv); GX_LoadPosMtxImm(mv, GX_PNMTX0);
    SetColorVtxFmt();
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);

    g_texSize   = GX_GetTexBufferSize(TEX_W, TEX_H, GX_TF_RGBA8, GX_FALSE, 0);
    g_canvasBuf = (u8 *)memalign(32, g_texSize);
    g_undoBuf   = (u8 *)memalign(32, g_texSize);
    GX_InitTexObj(&g_canvasTexObj, g_canvasBuf, TEX_W, TEX_H, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjFilterMode(&g_canvasTexObj, GX_NEAR, GX_NEAR);
}

int main(int argc, char **argv) {
    InitVideo();
    LWP_MutexInit(&g_pointsMutex, false); WPAD_Init(); PAD_Init(); USB_Initialize();
    g_usbRunning = true;
    LWP_CreateThread(&g_usbThread, UsbPollThread, NULL, NULL, 16 * 1024, 50);

    u32 totalBakedStrokes = 0;
    char hudLine[64];
    while (1) {
        WPAD_ScanPads(); PAD_ScanPads();
        if ((WPAD_ButtonsDown(0) & WPAD_BUTTON_HOME) || (PAD_ButtonsDown(0) & PAD_BUTTON_START)) break;

        // Первый кадр: запекаем чистый фон EFB в текстуру холста
        if (!g_canvasInitDone || g_clearReq) {
            g_clearReq = false;
            LWP_MutexLock(g_pointsMutex);
            g_pointCount = 0;
            g_bakeReq = false;
            LWP_MutexUnlock(g_pointsMutex);
            g_strokeStarted = false;
            totalBakedStrokes = 0;
            DrawQuad(0, 0, VIRT_W, VIRT_H, 25, 28, 36, 255);
            BakeEfbToCanvas();
            memcpy(g_undoBuf, g_canvasBuf, g_texSize);
            DCFlushRange(g_undoBuf, g_texSize);
            g_canvasInitDone = true;
        }

        if (g_undoReq) {
            g_undoReq = false;
            LWP_MutexLock(g_pointsMutex);
            g_pointCount = 0;
            g_bakeReq = false;
            LWP_MutexUnlock(g_pointsMutex);
            g_strokeStarted = false;
            memcpy(g_canvasBuf, g_undoBuf, g_texSize);
            DCFlushRange(g_canvasBuf, g_texSize);
            if (totalBakedStrokes > 0) totalBakedStrokes--;
        }

        // Рисуем запечённый бесконечный холст одним квадом
        DrawCanvasTexture();

        static StrokePoint framePts[MAX_POINTS];
        LWP_MutexLock(g_pointsMutex);
        int count = g_pointCount;
        bool penStillDown = g_penActive;
        bool needBake = g_bakeReq;
        if (count > 0) memcpy(framePts, g_points, count * sizeof(StrokePoint));
        if (needBake) {
            if (penStillDown && count > 0) {
                g_points[0] = g_points[count - 1];
                g_pointCount = 1;
            } else {
                g_pointCount = 0;
            }
            g_bakeReq = false;
        }
        LWP_MutexUnlock(g_pointsMutex);

        // Snapshot for undo on the FIRST point of a stroke (was count >= 2,
        // which silently dropped single-tap dots).
        if (count >= 1 && !g_strokeStarted) {
            memcpy(g_undoBuf, g_canvasBuf, g_texSize);
            DCFlushRange(g_undoBuf, g_texSize);
            g_strokeStarted = true;
        }

        for (int i = 0; i < count; i++) {
            float r1 = framePts[i].width * 0.5f;
            if (i > 0) {
                float r0 = framePts[i - 1].width * 0.5f;
                DrawSegment(framePts[i - 1].x, framePts[i - 1].y, r0, framePts[i].x, framePts[i].y, r1,
                            framePts[i].r, framePts[i].g, framePts[i].b);
            }
            DrawCircle(framePts[i].x, framePts[i].y, r1, framePts[i].r, framePts[i].g, framePts[i].b, 255);
        }

        if (needBake) {
            // Was (count >= 2 || g_strokeStarted) — a 1-point tap never baked.
            if (count >= 1 || g_strokeStarted) {
                BakeEfbToCanvas();
                if (!penStillDown) {
                    g_strokeStarted = false;
                    if (!g_tab.eraser) totalBakedStrokes++;
                }
            } else if (!penStillDown) {
                g_strokeStarted = false;
            }
        }

        // HUD рисуется строго ПОСЛЕ BakeEfbToCanvas(), чтобы не впечатываться в холст!
        DrawQuad(14, 10, 826, 76, 14, 17, 24, 238);
        DrawQuad(14, 10, 826, 3, g_tab.connected ? 90 : 255, g_tab.connected ? 235 : 80, g_tab.connected ? 185 : 80, 255);
        DrawQuad(14, 85, 826, 1, 45, 55, 72, 255);

        if (g_tab.connected) {
            DrawQuad(26, 21, 8, 8, 90, 255, 170, 255);
            DrawText(42, 17, 1.65f, 235, 245, 255, "Wacom CTE-440 Infinite Canvas");
            snprintf(hudLine, sizeof(hudLine), "Baked:%lu", (unsigned long)totalBakedStrokes);
            DrawText(345, 17, 1.55f, 95, 245, 180, hudLine);
            snprintf(hudLine, sizeof(hudLine), "RAW %02X %02X %02X %02X %02X %02X %02X %02X",
                     g_tab.raw[0], g_tab.raw[1], g_tab.raw[2], g_tab.raw[3], g_tab.raw[4], g_tab.raw[5], g_tab.raw[6], g_tab.raw[7]);
            DrawText(515, 17, 1.5f, 150, 175, 210, hudLine);

            DrawText(26, 39, 1.5f, 185, 200, 220, "Pressure");
            DrawQuad(120, 39, 190, 12, 32, 38, 52, 255);
            DrawQuad(120, 39, (g_tab.pressure / 511.0f) * 190.0f, 12,
                     (u8)(80 + (g_tab.pressure * 175) / 511), (u8)(230 - (g_tab.pressure * 60) / 511), (u8)(255 - (g_tab.pressure * 195) / 511), 255);
            snprintf(hudLine, sizeof(hudLine), "%3u", g_tab.pressure);
            DrawText(318, 39, 1.45f, 255, 220, 120, hudLine);

            DrawText(375, 39, 1.5f, 185, 200, 220, "Wheel");
            DrawQuad(445, 39, 165, 12, 32, 38, 52, 255);
            float knobX = 445.0f + ((g_brushScale - 0.25f) / 3.75f) * 151.0f;
            DrawQuad(knobX, 37, 14, 16, (g_tab.lastWheelStep > 0) ? 100 : (g_tab.lastWheelStep < 0 ? 255 : 105), 225, 255, 255);

            snprintf(hudLine, sizeof(hudLine), "%+d (%.1fx)", (int)g_tab.wheelTotal, g_brushScale);
            DrawText(618, 39, 1.45f, 130, 230, 255, hudLine);

            DrawQuad(778, 22, 48, 52, 24, 29, 40, 255);
            float prevR = (3.0f + ((g_tab.pressure > 0 ? g_tab.pressure : 180) * 21.0f / 511.0f) * g_brushScale) * 0.7f;
            if (prevR > 20.0f) prevR = 20.0f;
            DrawCircle(802.0f, 48.0f, prevR,
                       g_tab.eraser ? 120 : (g_tab.btn1 ? 255 : (g_tab.btn2 ? 90 : 120)),
                       g_tab.eraser ? 130 : (g_tab.btn1 ? 90 : (g_tab.btn2 ? 220 : 255)),
                       g_tab.eraser ? 150 : (g_tab.btn1 ? 110 : (g_tab.btn2 ? 255 : 150)), 255);

            DrawQuad(26, 60, 96, 18, g_tab.padBack ? 245 : 36, g_tab.padBack ? 75 : 44, g_tab.padBack ? 85 : 60, 255);
            DrawText(36, 61, 1.4f, 255, 255, 255, "Back:Clear");
            DrawQuad(132, 60, 96, 18, g_tab.padFwd ? 75 : 36, g_tab.padFwd ? 165 : 44, g_tab.padFwd ? 255 : 60, 255);
            DrawText(143, 61, 1.4f, 255, 255, 255, "Fwd:Undo");

            snprintf(hudLine, sizeof(hudLine), "X:%5u  Y:%4u   %s %s%s", g_tab.x, g_tab.y,
                     g_tab.eraser ? "Eraser" : "Stylus", g_tab.btn1 ? "[Btn1]" : "", g_tab.btn2 ? "[Btn2]" : "");
            DrawText(248, 61, 1.5f, 195, 245, 210, hudLine);

            if (g_tab.proximity) {
                float cx = (g_tab.x / WACOM_MAX_X) * VIRT_W, cy = (g_tab.y / WACOM_MAX_Y) * VIRT_H;
                float r  = 4.0f + ((g_tab.pressure * 20.0f) / 511.0f) * g_brushScale;
                u8 cr = g_tab.eraser ? 255 : 255, cg = g_tab.eraser ? 120 : 255, cb = g_tab.eraser ? 180 : 255;
                DrawQuad(cx - r, cy - 1, r * 2, 2, cr, cg, cb, 255);
                DrawQuad(cx - 1, cy - r, 2, r * 2, cr, cg, cb, 255);
            }
        } else {
            DrawQuad(28, 36, 10, 10, 255, 85, 85, 255);
            DrawText(48, 31, 1.85f, 255, 110, 110, "Waiting for Wacom CTE-440 (056A:0015)...");
            DrawText(48, 56, 1.4f, 150, 165, 190, "Connect USB tablet or press HOME / START to exit");
        }

        GX_DrawDone(); fbIndex ^= 1; GX_CopyDisp(xfb[fbIndex], GX_TRUE);
        VIDEO_SetNextFramebuffer(xfb[fbIndex]); VIDEO_Flush(); VIDEO_WaitVSync();
    }
    g_usbRunning = false;
    if (g_wacomFd >= 0) { USB_CloseDevice(&g_wacomFd); g_wacomFd = -1; }
    if (g_usbThread != LWP_THREAD_NULL) LWP_JoinThread(g_usbThread, NULL);
    return 0;
}
