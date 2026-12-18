/* -*- mode: c; tab-width: 4; c-basic-offset: 4; c-file-style: "linux" -*- */
//
// video_gpu_hd.inc：高清重制层，由 video_gpu.c 在 gGPU 定义之后包含（共用它的静态状态）。
//
// 思路：原版 8 位画面一点不动（仍由 video_gpu.c 逐像素精确绘制），每个 8 位表面再配一张
// 放大 iHD 倍的 RGBA「高清副本」。副本像素 a = 1 表示这里是高清美术的颜色，a = 0 表示这里
// 看原版。有高清图的绘制画进副本；没有的照常只画 8 位层，并把副本对应像素清成 a = 0。最终合成
// （present_hd.frag）再把两层合到一起，淡入淡出等调色板特效对两者用同一套公式。
//
// 精灵、头像、整幅画按内容找高清图：FNV-1a 64 位指纹，对象是 RLE 位图从宽高开始的全部字节
// （整幅画则是 64000 个索引），文件名 <指纹16位十六进制>.png，尺寸应为原图的 iHD 倍（不是则加载时缩放）。
//
// 地图地块不按内容找，按位置找：仙剑的墙、地板是同一小块地块到处重复，整景重绘后每处画得都不同。
// 每张地图的高清整景图切成 512 像素见方的块，存为 <美术包>/map/<地图号4位>/<列>_<行>.png（高清像素
// 坐标，原点是地图像素 (0,0) 乘倍数）。画地块时按「地图号 + 地图像素位置」从整景图里裁出这一块，
// 轮廓用原版地块的（原版图集的不透明位），所以相邻地块从同一张连续的画里裁出，没有接缝。
//
// 环境变量：
//   SDLPAL_HD_SCALE=<n>   放大倍数，0 或不设 = 关闭高清层
//   SDLPAL_HD_ART=<目录>  高清美术包
//   SDLPAL_HD_DUMP=<目录> 把画面里出现过的每张原图（.rle / .fbp）和 index.tsv 导出到这里
//   SDLPAL_HD_TINT=1      高清像素染品红，确认命中
//
// 字：美术包里的 glyphs.png（灰度，亮度 = 覆盖度）+ glyphs.tsv（字形键 x y 宽 高），由矢量字体离线按倍数
// 渲染（tools/make_glyphs.py）。字形键同 font.c（16 点阵字 = Unicode 码位）。颜色仍用原版传进来的调色板色。
//

extern SDL_Surface *STBIMG_Load(const char *file);
#ifdef PAL_HAS_PLATFORM_IMAGE
extern SDL_Surface *UTIL_PlatformLoadImage(const char *path);
#endif

static SDL_Surface *
HD_ImageLoad(
   const char *path
)
/*++
  读美术包里的图。单文件 IPA（2026-12-12）里精灵、法线深度等存 WebP：找不到 <名>.png 就读 <名>.webp（系统 ImageIO 解码）。
--*/
{
   SDL_Surface *s = STBIMG_Load(path);
#ifdef PAL_HAS_PLATFORM_IMAGE
   if (s == NULL)
   {
      size_t n = SDL_strlen(path);
      if (n > 4 && SDL_strcmp(path + n - 4, ".png") == 0)
      {
         char alt[PAL_MAX_PATH];
         SDL_snprintf(alt, sizeof(alt), "%.*s.webp", (int)(n - 4), path);
         s = UTIL_PlatformLoadImage(alt);
      }
   }
#endif
   return s;
}

#define HD_ATLAS_SIZE   4096
#define HD_SLOTS        16384
#define HD_MAX_SCALE    8
#define HD_CHUNK        512
#define HD_CHUNK_SLOTS_X 8             // 整景图块纹理：8×4 个 512 见方的槽（4096×2048），按最久没用的换
#define HD_CHUNK_SLOTS_Y 4
#define HD_CHUNK_SLOTS  (HD_CHUNK_SLOTS_X * HD_CHUNK_SLOTS_Y)
#define HD_MAP_W        (64 * 32 + 16)
#define HD_MAP_H        (128 * 16 + 8)
#define HD_RETRY_MS     2000            // 高清图读失败后隔多久再试（2026-12-14：原来一次失败就整张图 / 整局退回原版）
#define HD_CHUNK_BUDGET 96              // 解码后常驻的整景图块 + 法线深度块上限（每块 1 MiB），超了丢掉离视口远的

enum { kHDFile = 1, kHDBad = 2, kHDPanel = 3 };   // kHDPanel：运行时按尺寸拼的国风面板（VIDEO_HD_RegisterPanelRLE）

typedef struct tagGPUHDINSTANCE
{
   Sint16 dstX, dstY;
   Uint16 w, h;
   Uint16 srcX, srcY;
   Uint8  mode, shift, color, hd;   // hd: 0 = 无高清图，1 = 精灵（轮廓取高清 alpha），2 = 地图地块（轮廓取原版）
   Uint16 hdX, hdY;
   Uint16 padX, padY;               // 超框精灵：高清图比原版帧四周各多出这么多高清像素，四边形跟着外扩
   Uint16 fillX, fillY;             // 地图地块：填充地块高清版在高清图集里对应这一片的左上角（hd 带 32 时有效）
} GPUHDINSTANCE;

typedef struct tagHDENTRY
{
   Uint64 key;      // 0 = 空槽
   Uint8  state;    // kHDFile / kHDBad / kHDPanel
   Uint32 epoch;    // 装进高清图集时的图集代数；与当前代数不同就要重新装
   Uint16 x, y, w, h;   // 在高清图集里的位置和大小（超框精灵含外扩）
   Uint16 padX, padY;   // 超框精灵四周外扩（高清像素），其余为 0
   Uint64 qwRetryAt;    // 读图失败后，到这个时刻（SDL_GetTicks 毫秒）之前不再试；0 = 没失败过
} HDENTRY;

typedef struct tagHDEFFECTPARAMS
{
   EFFECTPARAMS base;
   Sint32       scale, pad[3];
} HDEFFECTPARAMS;

typedef struct tagHDPRESENTPARAMS
{
   Sint32 mode, step, color, scale, tint, light, nlights, ui;   // ui = 1：叠高清界面层
   float  focus[4];        // 焦点深度、景深强度、辉光强度、时间
   float  ambient[4];      // 环境光 rgb、主光强度
   float  keyDir[4];
   float  lightPos[8][4];  // 高清屏幕 x、y、高度、半径（每帧最多 8 盏：夜里一条街的灯笼 4 盏不够）
   float  lightCol[8][4];  // 颜色 rgb、闪烁幅度
   float  shaftA[3][4];    // 光柱：起点 x y、终点 x y（高清屏幕像素）
   float  shaftB[3][4];    // 起点宽、终点宽
   float  shaftC[3][4];    // 颜色 rgb×强度
   float  patchO[3][4];    // 地面窗光：起点 x y、窗格列数、行数
   float  patchUV[3][4];   // 两条边向量 U(x,y) V(x,y)
   float  patchC[3][4];    // 颜色 rgb×强度
   float  counts[4];       // 光柱数、窗光数
   float  rays[4];         // 户外光束：方向 cos、sin，间距，强度（高清像素）
   float  raysC[4];        // 颜色 rgb，宽度（0..1，占间距的比例）
   float  fx[4];           // 震屏偏移 x、y（高清屏幕像素，只挪游戏画面，不挪高清界面层）
   float  fx2[4];          // 技能动效：压暗、闪白、速度线、推镜（放大比例 - 1）
   float  fx3[4];          // 技能动效中心 x、y（高清屏幕像素），时间（秒）
   float  fxTint[4];       // 元素调色 rgb，强度
   float  safe[4];         // 安全区左上角（高清屏幕像素）：贴屏幕的纹理（光束、浮尘）以它为原点，满屏画布时安全区内不变
   float  amb[4];          // 过场满屏铺底：开关、亮度、模糊半径（高清像素）、放大余量
} HDPRESENTPARAMS;

typedef struct tagHDLIGHT
{
   float x, y, z, radius;  // 地图像素（原版 1 倍）
   float r, g, b, flicker;
} HDLIGHT;

typedef struct tagHDCFG
{
   int     nLights;
   HDLIGHT rgLights[32];        // 一张图最多 32 盏，每帧挑离画面最近的 4 盏
   int     nShafts, nPatches;
   float   rgShaft[16][9];     // x0 y0 x1 y1 w0 w1 r g b（地图像素），每帧挑最近 3 道
   float   rgPatch[16][11];    // ox oy ux uy vx vy nu nv r g b（地图像素），每帧挑最近 3 块
   float   rays[8];            // 户外光束：角度(度) 间距 宽度 强度 r g b，[7]=1 表示有
   float   ambient[3], keyDir[3], keyStrength, dof, bloom;
} HDCFG;

static struct
{
   int                      iScale;          // 0 = 关
   BOOL                     fTint;
   BOOL                     fHidden;     // 玩家切到「原版画面」：高清层照常维护（切回来立即生效），只是不显示
   char                     szArt[PAL_MAX_PATH];
   char                     szDump[PAL_MAX_PATH];

   SDL_GPUGraphicsPipeline *pSpritePipeline;
   SDL_GPUGraphicsPipeline *pEffectPipeline;
   SDL_GPUGraphicsPipeline *pPresentPipeline;
   SDL_GPUGraphicsPipeline *pCRTPipeline;      // 复古 CRT 滤镜（画到窗口时套上），第一次用到时建
   BOOL                     fCRT;
   INT                      iFX;             // 特效强度：0 关、1 标准、2 强（系统菜单「画面设置」）
   float                    fTrauma;         // 震屏能量 0..1，按时间衰减；偏移量 ∝ 能量
   Uint64                   qwShakeTick;     // 上次算震屏的时刻（毫秒）
   BOOL                     fShaken;         // 上一帧画面是挪过的（需要再出一帧归位）
   float                    fxDim, fxDimTo;      // 技能动效当前值 / 目标值（按时间平滑逼近）
   float                    fxZoom, fxZoomTo;
   float                    fxLines, fxLinesTo;
   float                    fxTint, fxTintTo;
   float                    fxTintRGB[3];
   float                    fxFlash, fxPunch;    // 闪白、命中推镜：瞬间拉满后衰减
   float                    fxCX, fxCY;          // 动效中心（高清屏幕像素）
   int                      iSkill;              // 正在放的技能（法术号），-1 = 没有
   BOOL                     fNoSave;         // 自动测试时不改玩家存的设置
   BOOL                     fAmbient;        // 过场（RNG）播放中：安全区外用当前画面放大模糊铺满
   BOOL                     fAutoPack;       // 没设环境变量、自动找到了 hd2d 美术包（手机 / 平板）
   SDL_GPUTexture          *pAtlas;          // RGBA8 高清图集（精灵、字、填充地块；地图整景图不进这里）
   SDL_GPUTexture          *pChunkTex;       // 地图整景图块（HD_CHUNK_SLOTS 个槽，2026-12-14）
   SDL_GPUTexture          *pScratch;        // RGBA8 高清副本的拷贝（阴影、水波读它）
   SDL_GPUTexture          *pIndex;          // 玩家看到的画面的高清副本（对应 pIndexTexture）
   SDL_GPUTexture          *pScreen;         // 最终合成结果
   SDL_GPUTexture          *pGBuf;           // 当前视口的法线深度
   BOOL                     fNight;          // SDLPAL_HD_LIGHT=night：夜景灯光
   SDL_GPUBuffer           *pVertexBuffer;
   Uint32                   uiVertexOffset;
   GPUHDINSTANCE           *pInstances;

   // 下一个实例用的高清图（DrawRLE 设好，AddInstance 取走）
   BOOL                     fPending;
   Uint8                    bPending;        // 1 = 精灵，2 = 地图地块，3 = 字
   Uint16                   wPendingX, wPendingY;
   Uint16                   wPendingPadX, wPendingPadY;   // 精灵的超框外扩（只在 bPending == 1 时有意义）
   BOOL                     fPendingFill;                 // 地图地块：有填充地块高清版（在高清图集 wPendingFillX/Y）
   Uint16                   wPendingFillX, wPendingFillY;
   int                      iPendingMX, iPendingMY;       // 地图地块：整块左上角的地图像素坐标

   HDENTRY                 *pEntries;
   Uint32                   dwEpoch;
   ATLASSHELVES             shelf;

   // 导出
   Uint64                  *pDumped;         // 已导出指纹的开放寻址表
   FILE                    *fpDumpIndex;

   // 截图
   char                     szCapture[PAL_MAX_PATH];

   // 统计
   DWORD                    dwHits, dwLoads, dwFrames;
   DWORD                    dwChunkLoads;    // 主线程自己解码的整景图块（后台预解码没赶上）
} gHD;

static struct
{
   // 当前帧的地图上下文（PAL_MakeScene 设置，画完清掉）
   int           iMap;
   const BYTE   *pBase;
   size_t        len;
   SDL_Surface  *pTarget;
   int           vx, vy;

   // 已登记的地图整景图
   int           iLoaded;          // -1 = 无
   int           cols, rows;
   Uint8        *pExists;          // 每块是否有文件
   SDL_Surface **ppChunks;         // 已解码的块
   Sint8        *pSlot;            // 每块在整景图块纹理里的槽，-1 = 不在
   int           rgSlotChunk[HD_CHUNK_SLOTS];   // 每个槽装的块号，-1 = 空
   Uint32        rgSlotUse[HD_CHUNK_SLOTS];     // 每个槽最近一次用到的序号（换槽挑最小的）
   Uint32        dwUse;
   Uint64       *pqwRetry;         // 每块读失败后的下次重试时刻：前 cols*rows 个整景图块，后 cols*rows 个法线深度块
   DWORD         dwHits;

   // 光影：map/<地图号>/g/<列>_<行>.png（法线 xyz + 深度），map/<地图号>/lights.txt
   Uint8        *pExistsG;
   SDL_Surface **ppG;
   BOOL          fLit;             // 这张图有法线深度
   HDCFG cfg[2];                       // [0] 白天，[1] 夜里（跟随游戏的夜晚调色板）
   int           lastVx, lastVy, gbufMap, gbufVx, gbufVy;
   BOOL          fSceneValid;
   BYTE         *pGBufCPU;         // 当前视口的法线深度（CPU 副本，取焦点深度用）
} gHDMap = { -1, NULL, 0, NULL, 0, 0, -1 };

#define HD_GLYPH_KEYS  0x20000

typedef struct tagHDGLYPH
{
   Uint16 sx, sy, sw, sh;   // 在字形图集里的位置（sw = 0 表示没有这个字）
   Uint16 ax, ay;           // 在高清图集里的位置
   Uint32 epoch;
} HDGLYPH;

static struct
{
   SDL_Surface *pSheet;     // RGBA：RGB 白，A = 覆盖度
   HDGLYPH     *pTable;
   DWORD        dwHits;
} gHDGlyph;

static VOID VIDEO_GPU_FlushBatch(VOID);
static SDL_GPUCommandBuffer *VIDEO_GPU_Commands(VOID);
static BYTE *VIDEO_GPU_RingMap(Uint32 uiSize, Uint32 *puiOffset);
static VOID VIDEO_GPU_UploadRegion(SDL_GPUCopyPass *pCopyPass, SDL_GPUTransferBuffer *pBuffer, Uint32 uiOffset,
   SDL_GPUTexture *pTexture, Uint32 x, Uint32 y, Uint32 w, Uint32 h);
static BOOL VIDEO_GPU_SubmitAndWait(VOID);

static Uint64
VIDEO_GPU_HDHash(
   const BYTE *p,
   size_t      len
)
{
   Uint64 h = FNV_OFFSET;
   size_t i;
   for (i = 0; i < len; i++)
   {
      h = (h ^ p[i]) * FNV_PRIME;
   }
   return h | 1;
}

static size_t
VIDEO_GPU_HDRLELength(
   const BYTE *pRLE,
   UINT        uiWidth,
   UINT        uiHeight
)
/*++
  RLE 位图从宽高开始到像素数据结束的字节数（整图，不按表面裁剪）。pRLE 指向宽高。
--*/
{
   const BYTE *p = pRLE + 4;
   UINT        uiLen = uiWidth * uiHeight, i;

   for (i = 0; i < uiLen;)
   {
      BYTE T = *p++;
      if ((T & 0x80) && T <= 0x80 + uiWidth)
      {
         i += T - 0x80;
      }
      else
      {
         p += T;
         i += T;
      }
   }
   return (size_t)(p - pRLE);
}

static HDENTRY *
VIDEO_GPU_HDSlot(
   Uint64 key
)
{
   Uint32 i = (Uint32)(key ^ (key >> 32)) & (HD_SLOTS - 1);
   while (gHD.pEntries[i].key != 0 && gHD.pEntries[i].key != key)
   {
      i = (i + 1) & (HD_SLOTS - 1);
   }
   return &gHD.pEntries[i];
}

static VOID
VIDEO_GPU_HDScanArt(
   VOID
)
/*++
  列出美术包目录里所有 <16位十六进制>.png，登记进指纹表。
--*/
{
   int    count = 0, i, n = 0, pass;
   char **files = NULL;

   for (pass = 0; pass < 2; pass++)          // *.png，再 *.webp（单文件 IPA 的精灵）
   {
   SDL_free(files);
   count = 0;
   files = SDL_GlobDirectory(gHD.szArt, pass ? "*.webp" : "*.png", 0, &count);
   for (i = 0; files != NULL && i < count; i++)
   {
      const char *name = SDL_strrchr(files[i], '/');
      Uint64      key;
      char       *end;

      name = name ? name + 1 : files[i];
      if (SDL_strlen(name) != (pass ? 21u : 20u))
      {
         continue;
      }
      key = SDL_strtoull(name, &end, 16);
      if (end != name + 16 || key == 0)
      {
         continue;
      }
      key |= 1;
      {
         HDENTRY *pSlot = VIDEO_GPU_HDSlot(key);
         if (pSlot->key == 0)
         {
            pSlot->key = key;
            pSlot->state = kHDFile;
            n++;
         }
      }
   }
   }
   SDL_free(files);
   UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] scale %d, %d pictures in %s\n", gHD.iScale, n, gHD.szArt);
}

static BOOL
VIDEO_HD_FindDefaultArt(
   char  *pszOut,
   size_t cb
)
/*++
  找默认美术包目录：先游戏数据目录下的 hd2d（iOS 即 Documents/hd2d，可用「文件」App / 访达拷进去），再 App 包里的 hd2d。
--*/
{
   const char   *rgBase[2];
   char         *pBase = (char *)SDL_GetBasePath();
   SDL_PathInfo  info;
   int           k;
#ifdef PAL_HD_ART_PREFIX
   {
      const char *pInstalled = PAL_HD_ART_PREFIX;      // 单文件 IPA 首次启动转换好的目录（已带 hd2d）
      if (pInstalled && pInstalled[0] && SDL_GetPathInfo(pInstalled, &info) && info.type == SDL_PATHTYPE_DIRECTORY)
      {
         SDL_strlcpy(pszOut, pInstalled, cb);
         return TRUE;
      }
   }
#endif
   rgBase[0] = PAL_PREFIX;
   rgBase[1] = pBase;
   for (k = 0; k < 2; k++)
   {
      if (rgBase[k] == NULL) continue;
      SDL_snprintf(pszOut, cb, "%s%shd2d", rgBase[k],
         (rgBase[k][0] && rgBase[k][SDL_strlen(rgBase[k]) - 1] != '/') ? "/" : "");
      if (SDL_GetPathInfo(pszOut, &info) && info.type == SDL_PATHTYPE_DIRECTORY) return TRUE;
   }
   pszOut[0] = '\0';
   return FALSE;
}

BOOL
VIDEO_HD_AutoPack(
   VOID
)
{
   return gHD.fAutoPack;
}

BOOL
VIDEO_HD_ArtPresent(
   VOID
)
/*++
  装了高清美术包（不管高清层开没开起来）：开不起来时据此提示玩家。
--*/
{
   char sz[PAL_MAX_PATH];
   return SDL_getenv("SDLPAL_HD_ART") != NULL || VIDEO_HD_FindDefaultArt(sz, sizeof(sz));
}

static SDL_Surface *
VIDEO_GPU_HDLoadPictureEx(
   Uint64      key,
   const char *pszSuffix,
   int         iWidth,
   int         iHeight
)
/*++
  读一张高清图（<指纹><后缀>.png），转成 RGBA32 并缩放到 iWidth x iHeight。失败返回 NULL。
--*/
{
   SDL_Surface *pRaw = HD_ImageLoad(PAL_va(0, "%s/%016llx%s.png", gHD.szArt, (unsigned long long)key, pszSuffix));
   SDL_Surface *pRGBA;

   if (pRaw == NULL)
   {
      return NULL;
   }
   pRGBA = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
   SDL_DestroySurface(pRaw);
   if (pRGBA != NULL && (pRGBA->w != iWidth || pRGBA->h != iHeight))
   {
      SDL_Surface *pScaled = SDL_ScaleSurface(pRGBA, iWidth, iHeight, SDL_SCALEMODE_LINEAR);
      SDL_DestroySurface(pRGBA);
      pRGBA = pScaled;
   }
   return pRGBA;
}

static SDL_Surface *
VIDEO_GPU_HDLoadPicture(
   Uint64 key,
   int    iWidth,
   int    iHeight
)
{
   return VIDEO_GPU_HDLoadPictureEx(key, "", iWidth, iHeight);
}

static SDL_Surface *
VIDEO_GPU_HDLoadSprite(
   Uint64 key,
   UINT   uiWidth,
   UINT   uiHeight,
   int   *piPadX,
   int   *piPadY
)
/*++
  读精灵的高清图。通常正好是原图的 4 倍；比 4 倍大的是「超框图」：AI 画的 Q 版大头、发髻、鸡冠、脚下影子
  超出了原版帧，原图在它正中、四周对称外扩（2026-12-12 用户真机发现 NPC 头顶被平切、道具被切成方块）。
  按 4 倍图的比例缩放到当前倍数，四周外扩量（当前倍数下的高清像素）写进 *piPadX / *piPadY。
--*/
{
   SDL_Surface *pRaw = HD_ImageLoad(PAL_va(0, "%s/%016llx.png", gHD.szArt, (unsigned long long)key));
   SDL_Surface *pRGBA;
   int          s = gHD.iScale, padX = 0, padY = 0, W, H;

   *piPadX = *piPadY = 0;
   if (pRaw == NULL)
   {
      return NULL;
   }
   pRGBA = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
   SDL_DestroySurface(pRaw);
   if (pRGBA == NULL)
   {
      return NULL;
   }
   if (pRGBA->w > (int)uiWidth * 4 || pRGBA->h > (int)uiHeight * 4)
   {
      padX = SDL_max(pRGBA->w - (int)uiWidth * 4, 0) / 2 * s / 4;
      padY = SDL_max(pRGBA->h - (int)uiHeight * 4, 0) / 2 * s / 4;
   }
   W = (int)uiWidth * s + 2 * padX;
   H = (int)uiHeight * s + 2 * padY;
   if (pRGBA->w != W || pRGBA->h != H)
   {
      SDL_Surface *pScaled = SDL_ScaleSurface(pRGBA, W, H, SDL_SCALEMODE_LINEAR);
      SDL_DestroySurface(pRGBA);
      pRGBA = pScaled;
   }
   *piPadX = padX;
   *piPadY = padY;
   return pRGBA;
}

static BOOL
VIDEO_GPU_HDUpload(
   SDL_GPUTexture    *pTexture,
   const SDL_Surface *pRGBA,
   int                x,
   int                y
)
/*++
  把 RGBA32 表面传到纹理的 (x, y)。大图用临时传输缓冲。
--*/
{
   SDL_GPUTransferBuffer *pBuffer = gGPU.pRing;
   SDL_GPUCopyPass       *pCopyPass;
   Uint32                 uiBytes = pRGBA->w * pRGBA->h * 4, uiOffset = 0;
   BYTE                  *pMapped;
   int                    row;

   if (uiBytes <= RING_BYTES / 2)
   {
      pMapped = VIDEO_GPU_RingMap(uiBytes, &uiOffset);
   }
   else
   {
      SDL_GPUTransferBufferCreateInfo info;
      SDL_zero(info);
      info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
      info.size = uiBytes;
      pBuffer = SDL_CreateGPUTransferBuffer(gGPU.pDevice, &info);
      pMapped = pBuffer ? (BYTE *)SDL_MapGPUTransferBuffer(gGPU.pDevice, pBuffer, false) : NULL;
      if (pMapped == NULL)
      {
         return FALSE;
      }
   }
   for (row = 0; row < pRGBA->h; row++)
   {
      memcpy(pMapped + row * pRGBA->w * 4, (const BYTE *)pRGBA->pixels + row * pRGBA->pitch, pRGBA->w * 4);
   }
   SDL_UnmapGPUTransferBuffer(gGPU.pDevice, pBuffer);
   pCopyPass = SDL_BeginGPUCopyPass(VIDEO_GPU_Commands());
   VIDEO_GPU_UploadRegion(pCopyPass, pBuffer, uiOffset, pTexture, x, y, pRGBA->w, pRGBA->h);
   SDL_EndGPUCopyPass(pCopyPass);
   if (pBuffer != gGPU.pRing)
   {
      SDL_ReleaseGPUTransferBuffer(gGPU.pDevice, pBuffer);
   }
   return TRUE;
}

static BOOL
VIDEO_GPU_HDPlace(
   int     w,
   int     h,
   Uint16 *px,
   Uint16 *py
)
/*++
  在高清图集里按货架找位置；满了返回 FALSE。
--*/
{
   ATLASSHELVES *s = &gHD.shelf;
   if (w > HD_ATLAS_SIZE || h > HD_ATLAS_SIZE)
   {
      return FALSE;
   }
   if (s->x + w > HD_ATLAS_SIZE)
   {
      s->y += s->height;
      s->x = 0;
      s->height = 0;
   }
   if (s->y + h > HD_ATLAS_SIZE)
   {
      return FALSE;
   }
   *px = (Uint16)s->x;
   *py = (Uint16)s->y;
   s->x += w;
   s->height = SDL_max(s->height, h);
   return TRUE;
}

static BOOL
VIDEO_GPU_HDPlaceOrReset(
   int     w,
   int     h,
   Uint16 *px,
   Uint16 *py
)
/*++
  找位置；图集满了就先把已排队、还引用旧位置的绘制画掉，再整个清空重来（所有条目按代数失效）。
--*/
{
   if (VIDEO_GPU_HDPlace(w, h, px, py))
   {
      return TRUE;
   }
   VIDEO_GPU_FlushBatch();
   SDL_zero(gHD.shelf);
   gHD.dwEpoch++;
   UTIL_LogOutput(LOGLEVEL_INFO, "[HD] atlas full, reset (epoch %u)\n", gHD.dwEpoch);
   return VIDEO_GPU_HDPlace(w, h, px, py);
}

static SDL_Surface *
VIDEO_HD_BuildPanel(
   int w,
   int h,
   int c
)
/*++
  国风面板（2026-12-11）：ui/panel9.png（tools/make_panel9.py，角 130 / 中段 300 像素）按九宫格拉伸成 w x h，
  四角缩成 c 像素见方不变形，四边与中间拉伸。素材缺失返回 NULL。
--*/
{
   static SDL_Surface *pSrc = NULL;
   SDL_Surface *pOut;
   const int    C = 130, E = 300;
   int          sx[4] = { 0, C, C + E, C + E + C }, dx[4], dy[4], i, j;
   if (pSrc == NULL)
   {
      SDL_Surface *pRaw = HD_ImageLoad(PAL_va(0, "%s/ui/panel9.png", gHD.szArt));
      if (pRaw == NULL) return NULL;
      pSrc = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
      SDL_DestroySurface(pRaw);
      if (pSrc == NULL) return NULL;
      SDL_SetSurfaceBlendMode(pSrc, SDL_BLENDMODE_NONE);
   }
   if (w <= 0 || h <= 0) return NULL;
   if (c > w / 2) c = w / 2;
   if (c > h / 2) c = h / 2;
   dx[0] = 0; dx[1] = c; dx[2] = w - c; dx[3] = w;
   dy[0] = 0; dy[1] = c; dy[2] = h - c; dy[3] = h;
   pOut = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
   if (pOut == NULL) return NULL;
   SDL_FillSurfaceRect(pOut, NULL, 0);
   for (j = 0; j < 3; j++)
   {
      for (i = 0; i < 3; i++)
      {
         SDL_Rect r = { sx[i], sx[j], sx[i + 1] - sx[i], sx[j + 1] - sx[j] };
         SDL_Rect d = { dx[i], dy[j], dx[i + 1] - dx[i], dy[j + 1] - dy[j] };
         if (d.w > 0 && d.h > 0) SDL_BlitSurfaceScaled(pSrc, &r, pOut, &d, SDL_SCALEMODE_LINEAR);
      }
   }
   return pOut;
}

BOOL
VIDEO_HD_RegisterPanelRLE(
   LPCBITMAPRLE lpBitmapRLE
)
/*++
  把这张（纯色占位）精灵登记成「国风面板」：高清层画它时按它的尺寸现拼一张面板（菜单框用，PAL_ModernBox）。
  面板素材不可用返回 FALSE（调用方退回旧画法）。
--*/
{
   static int iArt = -1;    // 素材是否存在：-1 未查
   if (iArt < 0)
   {
      SDL_Surface *t = VIDEO_HD_BuildPanel(8, 8, 2);
      iArt = (t != NULL);
      if (t) SDL_DestroySurface(t);
   }
   if (!iArt) return FALSE;
   const BYTE *pRLE = lpBitmapRLE;
   UINT        w, h;
   Uint64      key;
   HDENTRY    *pEntry;
   if (gHD.pEntries == NULL || pRLE == NULL || gHD.iScale <= 0) return FALSE;
   w = PAL_RLEGetWidth(lpBitmapRLE); h = PAL_RLEGetHeight(lpBitmapRLE);
   if (pRLE[0] == 0x02 && pRLE[1] == 0x00 && pRLE[2] == 0x00 && pRLE[3] == 0x00) pRLE += 4;
   key = VIDEO_GPU_HDHash(pRLE, VIDEO_GPU_HDRLELength(pRLE, w, h));
   pEntry = VIDEO_GPU_HDSlot(key);
   if (pEntry->key == key && pEntry->state == kHDPanel) return TRUE;
   pEntry->key = key;
   pEntry->state = kHDPanel;
   pEntry->epoch = 0;
   return TRUE;
}

static HDENTRY *
VIDEO_GPU_HDFind(
   Uint64 key,
   UINT   uiWidth,
   UINT   uiHeight,
   BOOL   fSprite
)
/*++
  找到这张原图的高清图并保证它在高清图集里；没有高清图返回 NULL。
  fSprite：精灵，允许超框图（VIDEO_GPU_HDLoadSprite）；填充地块必须严格是原图的倍数。
--*/
{
   HDENTRY *pEntry;
   int      w = (int)uiWidth * gHD.iScale, h = (int)uiHeight * gHD.iScale;

   if (gHD.pEntries == NULL)
   {
      return NULL;
   }
   pEntry = VIDEO_GPU_HDSlot(key);
   if (pEntry->key != key || (pEntry->state != kHDFile && pEntry->state != kHDPanel))
   {
      return NULL;
   }
   if (pEntry->epoch != gHD.dwEpoch || pEntry->w != w + 2 * pEntry->padX || pEntry->h != h + 2 * pEntry->padY)
   {
      int          padX = 0, padY = 0;
      SDL_Surface *pRGBA;
      if (SDL_GetTicks() < pEntry->qwRetryAt)
      {
         return NULL;                     // 刚读失败过：这段时间照原版画，到点再试
      }
      pRGBA = (pEntry->state == kHDPanel) ? VIDEO_HD_BuildPanel(w, h, 14 * gHD.iScale)
            : fSprite ? VIDEO_GPU_HDLoadSprite(key, uiWidth, uiHeight, &padX, &padY)
                      : VIDEO_GPU_HDLoadPicture(key, w, h);
      if (pRGBA == NULL)
      {
         //
         // 条目来自启动时的文件索引，文件是在的；读不出多半是一时的（内存紧、存储忙）。
         // 原来直接标坏，这张图整局都退回原版（用户反馈「玩着玩着高清掉了」）；改成隔 HD_RETRY_MS 再试。
         //
         if (pEntry->qwRetryAt == 0)
         {
            UTIL_LogOutput(LOGLEVEL_ERROR, "[HD] cannot load %016llx.png, will retry\n", (unsigned long long)key);
         }
         pEntry->qwRetryAt = SDL_GetTicks() + HD_RETRY_MS;
         return NULL;
      }
      if (!VIDEO_GPU_HDPlaceOrReset(pRGBA->w, pRGBA->h, &pEntry->x, &pEntry->y))
      {
         SDL_DestroySurface(pRGBA);
         pEntry->state = kHDBad;
         return NULL;
      }
      VIDEO_GPU_HDUpload(gHD.pAtlas, pRGBA, pEntry->x, pEntry->y);
      pEntry->epoch = gHD.dwEpoch;
      pEntry->w = (Uint16)pRGBA->w;
      pEntry->h = (Uint16)pRGBA->h;
      pEntry->padX = (Uint16)padX;
      pEntry->padY = (Uint16)padY;
      SDL_DestroySurface(pRGBA);
      gHD.dwLoads++;
   }
   gHD.dwHits++;
   return pEntry;
}

static VOID
VIDEO_GPU_HDDump(
   Uint64      key,
   const char *pszKind,
   const BYTE *pData,
   size_t      len,
   UINT        uiWidth,
   UINT        uiHeight
)
/*++
  导出模式：每个指纹只导出一次原始数据，并在 index.tsv 里记下当时的调色板与场景。
--*/
{
   Uint32 i;
   FILE  *fp;

   if (gHD.pDumped == NULL)
   {
      return;
   }
   i = (Uint32)(key ^ (key >> 32)) & (HD_SLOTS * 4 - 1);
   while (gHD.pDumped[i] != 0)
   {
      if (gHD.pDumped[i] == key)
      {
         return;
      }
      i = (i + 1) & (HD_SLOTS * 4 - 1);
   }
   gHD.pDumped[i] = key;

   fp = fopen(PAL_va(0, "%s/%016llx.%s", gHD.szDump, (unsigned long long)key, pszKind), "wb");
   if (fp != NULL)
   {
      fwrite(pData, 1, len, fp);
      fclose(fp);
   }
   if (gHD.fpDumpIndex != NULL)
   {
      fprintf(gHD.fpDumpIndex, "%016llx\t%s\t%u\t%u\t%d\t%d\t%d\n", (unsigned long long)key, pszKind,
         uiWidth, uiHeight, gpGlobals ? gpGlobals->wNumPalette : -1,
         gpGlobals ? gpGlobals->fNightPalette : -1, gpGlobals ? gpGlobals->wNumScene : -1);
      fflush(gHD.fpDumpIndex);
   }
}

//
// ---- 地图整景图 ----
//

static VOID
VIDEO_GPU_HDFrameStats(
   VOID
)
/*++
  每次上屏调用（2026-12-14，用户反馈大地图走路卡顿）：两次上屏间隔超过 40ms、且这段时间里高清层干了活（读图、主线程解地图块、
  图集满重置），写一行日志。不干活的长间隔（等按键、对话）不写。手机日志 save/sdlpal.log 里也能看到。
--*/
{
   static Uint64 s_qwLast;
   static DWORD  s_dwLoads, s_dwChunks, s_dwEpoch;
   Uint64        now = SDL_GetTicksNS();
   if (s_qwLast != 0 && now - s_qwLast > 40 * SDL_NS_PER_MS &&
       (gHD.dwLoads != s_dwLoads || gHD.dwChunkLoads != s_dwChunks || gHD.dwEpoch != s_dwEpoch))
   {
      UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] slow frame %u ms: %u loads, %u chunk decodes, %u atlas resets\n",
         (unsigned)((now - s_qwLast) / SDL_NS_PER_MS), (unsigned)(gHD.dwLoads - s_dwLoads),
         (unsigned)(gHD.dwChunkLoads - s_dwChunks), (unsigned)(gHD.dwEpoch - s_dwEpoch));
   }
   s_qwLast = now;
   s_dwLoads = gHD.dwLoads;
   s_dwChunks = gHD.dwChunkLoads;
   s_dwEpoch = gHD.dwEpoch;
}

static VOID
VIDEO_GPU_HDMapUnload(
   VOID
)
{
   int i;
   if (gHDMap.ppChunks != NULL)
   {
      for (i = 0; i < gHDMap.cols * gHDMap.rows; i++)
      {
         if (gHDMap.ppChunks[i] != NULL)
         {
            SDL_DestroySurface(gHDMap.ppChunks[i]);
         }
      }
   }
   if (gHDMap.ppG != NULL)
   {
      for (i = 0; i < gHDMap.cols * gHDMap.rows; i++)
      {
         if (gHDMap.ppG[i] != NULL)
         {
            SDL_DestroySurface(gHDMap.ppG[i]);
         }
      }
   }
   SDL_free(gHDMap.ppG);
   SDL_free(gHDMap.pExistsG);
   gHDMap.ppG = NULL;
   gHDMap.pExistsG = NULL;
   gHDMap.fLit = FALSE;
   gHDMap.cfg[0].nLights = gHDMap.cfg[1].nLights = 0;
   gHDMap.gbufMap = -1;
   SDL_free(gHDMap.ppChunks);
   SDL_free(gHDMap.pExists);
   SDL_free(gHDMap.pSlot);
   SDL_free(gHDMap.pqwRetry);
   gHDMap.ppChunks = NULL;
   gHDMap.pExists = NULL;
   gHDMap.pSlot = NULL;
   gHDMap.pqwRetry = NULL;
   gHDMap.iLoaded = -1;
}

static VOID
VIDEO_GPU_HDMapLoad(
   int iMap
)
/*++
  换地图：登记这张地图有哪些整景图块（只看文件在不在，用到时才解码）。
--*/
{
   int         count = 0, i, n = 0;
   char      **files;
   const char *dir;

   VIDEO_GPU_HDMapUnload();
   gHDMap.iLoaded = iMap;
   gHDMap.cols = (HD_MAP_W * gHD.iScale + HD_CHUNK - 1) / HD_CHUNK;
   gHDMap.rows = (HD_MAP_H * gHD.iScale + HD_CHUNK - 1) / HD_CHUNK;
   gHDMap.pExists = (Uint8 *)SDL_calloc(gHDMap.cols * gHDMap.rows, 1);
   gHDMap.ppChunks = (SDL_Surface **)SDL_calloc(gHDMap.cols * gHDMap.rows, sizeof(SDL_Surface *));
   gHDMap.pSlot = (Sint8 *)SDL_malloc(gHDMap.cols * gHDMap.rows);
   gHDMap.pqwRetry = (Uint64 *)SDL_calloc(2 * gHDMap.cols * gHDMap.rows, sizeof(Uint64));
   if (gHDMap.pSlot != NULL)
   {
      SDL_memset(gHDMap.pSlot, -1, gHDMap.cols * gHDMap.rows);
   }
   for (i = 0; i < HD_CHUNK_SLOTS; i++)
   {
      gHDMap.rgSlotChunk[i] = -1;      // 换地图：槽全空（纹理内容不用清，块号对不上就不会读到）
   }
   if (gHDMap.pExists == NULL || gHDMap.ppChunks == NULL || gHDMap.pSlot == NULL || gHDMap.pqwRetry == NULL)
   {
      VIDEO_GPU_HDMapUnload();
      gHDMap.iLoaded = iMap;
      return;
   }

   dir = PAL_va(0, "%s/map/%04d", gHD.szArt, iMap);
   {
      //
      // 整景图块可以是 <列>_<行>.png（原始无损）或 <列>_<行>.jpg（发行压缩包，tools/pack_compress.py；
      // 有透明的另带 <列>_<行>.a.png 灰度透明度）。两种都认。
      // 有系统解码器的平台还认 <列>_<行>.avif（资源包原样，安卓装机不再转 JPEG，用到时解码，2026-12-12）。
      //
      static const char *rgPat[3] = { "*.png", "*.jpg", "*.avif" };
      static const char *rgFmt[3] = { "%d_%d.png%n", "%d_%d.jpg%n", "%d_%d.avif%n" };
      int k;
#ifdef PAL_HAS_PLATFORM_IMAGE
      const int nPat = 3;
#else
      const int nPat = 2;
#endif
      for (k = 0; k < nPat; k++)
      {
         files = SDL_GlobDirectory(dir, rgPat[k], 0, &count);
         for (i = 0; files != NULL && i < count; i++)
         {
            const char *name = SDL_strrchr(files[i], '/');
            int         cx, cy, len = 0;
            name = name ? name + 1 : files[i];
            if (SDL_sscanf(name, rgFmt[k], &cx, &cy, &len) == 2 && len == (int)SDL_strlen(name) &&
                cx >= 0 && cy >= 0 && cx < gHDMap.cols && cy < gHDMap.rows && !gHDMap.pExists[cy * gHDMap.cols + cx])
            {
               gHDMap.pExists[cy * gHDMap.cols + cx] = 1;
               n++;
            }
         }
         SDL_free(files);
      }
   }

   //
   // 法线深度块与灯光
   //
   gHDMap.pExistsG = (Uint8 *)SDL_calloc(gHDMap.cols * gHDMap.rows, 1);
   gHDMap.ppG = (SDL_Surface **)SDL_calloc(gHDMap.cols * gHDMap.rows, sizeof(SDL_Surface *));
   if (gHDMap.pExistsG != NULL && gHDMap.ppG != NULL)
   {
      int ng = 0;
      files = SDL_GlobDirectory(PAL_va(0, "%s/map/%04d/g", gHD.szArt, iMap), "*_*.*", 0, &count);
      for (i = 0; files != NULL && i < count; i++)
      {
         const char *name = SDL_strrchr(files[i], '/');
         int         cx, cy, len = 0, len2 = 0;
         name = name ? name + 1 : files[i];
         SDL_sscanf(name, "%d_%d.webp%n", &cx, &cy, &len2);       // 单文件 IPA 的法线深度块是 WebP
         if ((SDL_sscanf(name, "%d_%d.png%n", &cx, &cy, &len) == 2 && len == (int)SDL_strlen(name) ||
              len2 == (int)SDL_strlen(name)) &&
             cx >= 0 && cy >= 0 && cx < gHDMap.cols && cy < gHDMap.rows)
         {
            gHDMap.pExistsG[cy * gHDMap.cols + cx] = 1;
            ng++;
         }
      }
      SDL_free(files);
      gHDMap.fLit = ng > 0;
   }
   {
      int k;
      for (k = 0; k < 2; k++)
      {
         gHDMap.cfg[k].ambient[0] = gHDMap.cfg[k].ambient[1] = gHDMap.cfg[k].ambient[2] = (k == 0) ? 1.0f : 0.45f;
         gHDMap.cfg[k].keyDir[0] = -0.4f; gHDMap.cfg[k].keyDir[1] = 0.5f; gHDMap.cfg[k].keyDir[2] = 0.75f;
         gHDMap.cfg[k].keyStrength = 0.0f;
         gHDMap.cfg[k].dof = 0.0f;
         gHDMap.cfg[k].bloom = 0.0f;
         gHDMap.cfg[k].nLights = 0;
      }
   }
   {
      //
      // lights.txt：每行一项。前缀 day. 只进白天配置，night. 只进夜里配置，没有前缀两边都进。
      //   ambient r g b | key x y z 强度 | dof 强度 | bloom 强度 | light x y 高度 半径 r g b 闪烁
      //   shaft x0 y0 x1 y1 w0 w1 r g b（窗口斜射进来的光柱）
      //   patch ox oy ux uy vx vy nu nv r g b（地上的窗格光斑：平行四边形，nu x nv 个窗格）
      //
      FILE *fp = fopen(PAL_va(0, "%s/map/%04d/lights.txt", gHD.szArt, iMap), "r");
      char  line[256];
      while (fp != NULL && fgets(line, sizeof(line), fp) != NULL)
      {
         char *p = line;
         float v[11];
         int   k, k0 = 0, k1 = 1;
         if (SDL_strncmp(p, "night.", 6) == 0) { k0 = k1 = 1; p += 6; }
         else if (SDL_strncmp(p, "day.", 4) == 0) { k0 = k1 = 0; p += 4; }
         for (k = k0; k <= k1; k++)
         {
            if (SDL_sscanf(p, "ambient %f %f %f", &v[0], &v[1], &v[2]) == 3)
            {
               gHDMap.cfg[k].ambient[0] = v[0]; gHDMap.cfg[k].ambient[1] = v[1]; gHDMap.cfg[k].ambient[2] = v[2];
            }
            else if (SDL_sscanf(p, "key %f %f %f %f", &v[0], &v[1], &v[2], &v[3]) == 4)
            {
               gHDMap.cfg[k].keyDir[0] = v[0]; gHDMap.cfg[k].keyDir[1] = v[1]; gHDMap.cfg[k].keyDir[2] = v[2];
               gHDMap.cfg[k].keyStrength = v[3];
            }
            else if (SDL_sscanf(p, "dof %f", &v[0]) == 1)
            {
               gHDMap.cfg[k].dof = v[0];
            }
            else if (SDL_sscanf(p, "bloom %f", &v[0]) == 1)
            {
               gHDMap.cfg[k].bloom = v[0];
            }
            else if (SDL_sscanf(p, "rays %f %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7)
            {
               SDL_memcpy(gHDMap.cfg[k].rays, v, 7 * sizeof(float));
               gHDMap.cfg[k].rays[7] = 1.0f;
            }
            else if (gHDMap.cfg[k].nShafts < 16 &&
                     SDL_sscanf(p, "shaft %f %f %f %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) == 9)
            {
               SDL_memcpy(gHDMap.cfg[k].rgShaft[gHDMap.cfg[k].nShafts++], v, 9 * sizeof(float));
            }
            else if (gHDMap.cfg[k].nPatches < 16 &&
                     SDL_sscanf(p, "patch %f %f %f %f %f %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10]) == 11)
            {
               SDL_memcpy(gHDMap.cfg[k].rgPatch[gHDMap.cfg[k].nPatches++], v, 11 * sizeof(float));
            }
            else if (gHDMap.cfg[k].nLights < 32 &&
                     SDL_sscanf(p, "light %f %f %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8)
            {
               HDLIGHT *L = &gHDMap.cfg[k].rgLights[gHDMap.cfg[k].nLights++];
               L->x = v[0]; L->y = v[1]; L->z = v[2]; L->radius = v[3];
               L->r = v[4]; L->g = v[5]; L->b = v[6]; L->flicker = v[7];
            }
         }
      }
      if (fp != NULL)
      {
         fclose(fp);
      }
   }
   UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] map %d: %d painted chunks, lighting %s, lights day %d / night %d\n", iMap, n,
      gHDMap.fLit ? "on" : "off", gHDMap.cfg[0].nLights, gHDMap.cfg[1].nLights);
}

static VOID VIDEO_GPU_HDPrefetchReset(VOID);
static VOID VIDEO_GPU_HDPrefetchView(int vx, int vy);

VOID
VIDEO_GPU_SetMapContext(
   INT             iMapNum,
   const void     *pTileSprite,
   INT             iTileSpriteSize,
   SDL_Surface    *pTarget,
   INT             iViewportX,
   INT             iViewportY
)
/*++
  场景绘制前后调用：告诉高清层当前地图、地块数据的内存范围、画到哪个表面、视口位置。
  iMapNum < 0 表示地块画完了。
--*/
{
   gHDMap.iMap = iMapNum;
   if (iMapNum >= 0)
   {
      gHDMap.lastVx = iViewportX;
      gHDMap.lastVy = iViewportY;
      gHDMap.fSceneValid = TRUE;
   }
   gHDMap.pBase = (const BYTE *)pTileSprite;
   gHDMap.len = (iTileSpriteSize > 0) ? (size_t)iTileSpriteSize : 0;
   gHDMap.pTarget = pTarget;
   gHDMap.vx = iViewportX;
   gHDMap.vy = iViewportY;
   if (gHD.iScale && gHD.szArt[0] != '\0' && iMapNum >= 0 && iMapNum != gHDMap.iLoaded)
   {
      VIDEO_GPU_HDMapLoad(iMapNum);
      VIDEO_GPU_HDPrefetchReset();
   }
   if (iMapNum >= 0 && iMapNum == gHDMap.iLoaded)
   {
      VIDEO_GPU_HDPrefetchView(iViewportX, iViewportY);
   }
   if (iMapNum < 0 || !gHD.iScale || gHDMap.pExists == NULL || HD_CHUNK % gHD.iScale != 0)   // 整景图块要按原版整像素切片
   {
      gHDMap.pBase = NULL;
   }
}

static SDL_Surface *
VIDEO_GPU_HDLoadChunkFile(
   const char *pszBase,
   int         iSize
)
/*++
  读一个整景图块 / 法线深度块：先找 <base>.jpg（可带 <base>.a.png 透明度），再找 <base>.png；
  转 RGBA32，不是 iSize 见方就双线性放大（发行包里法线深度块存 1/4 尺寸，打光本来就是平滑的）。
--*/
{
   char         path[PAL_MAX_PATH];
   SDL_Surface *pRaw, *pRGBA;
   BOOL         fJpg = TRUE;

   SDL_snprintf(path, sizeof(path), "%s.jpg", pszBase);
   pRaw = HD_ImageLoad(path);
   if (pRaw == NULL)
   {
      fJpg = FALSE;
      SDL_snprintf(path, sizeof(path), "%s.png", pszBase);
      pRaw = HD_ImageLoad(path);
   }
#ifdef PAL_HAS_PLATFORM_IMAGE
   if (pRaw == NULL)
   {
      SDL_snprintf(path, sizeof(path), "%s.avif", pszBase);
      pRaw = UTIL_PlatformLoadImage(path);
   }
#endif
   if (pRaw == NULL) return NULL;
   pRGBA = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
   SDL_DestroySurface(pRaw);
   if (pRGBA == NULL) return NULL;
   if (fJpg)
   {
      SDL_Surface *pA;
      SDL_snprintf(path, sizeof(path), "%s.a.png", pszBase);
      pA = HD_ImageLoad(path);
      if (pA != NULL)
      {
         SDL_Surface *pA32 = SDL_ConvertSurface(pA, SDL_PIXELFORMAT_RGBA32);
         SDL_DestroySurface(pA);
         if (pA32 != NULL && pA32->w == pRGBA->w && pA32->h == pRGBA->h)
         {
            int j, i;
            for (j = 0; j < pRGBA->h; j++)
            {
               BYTE       *d = (BYTE *)pRGBA->pixels + j * pRGBA->pitch;
               const BYTE *a = (const BYTE *)pA32->pixels + j * pA32->pitch;
               for (i = 0; i < pRGBA->w; i++) d[i * 4 + 3] = a[i * 4];
            }
         }
         SDL_DestroySurface(pA32);
      }
   }
   if (pRGBA->w != iSize || pRGBA->h != iSize)
   {
      SDL_Surface *pScaled = SDL_ScaleSurface(pRGBA, iSize, iSize, SDL_SCALEMODE_LINEAR);
      SDL_DestroySurface(pRGBA);
      pRGBA = pScaled;
   }
   return pRGBA;
}

//
// 整景图块后台预解码（2026-12-12）：安卓资源包里的地图块是 AVIF，软件解码一块几十到几百毫秒，
// 原来装机时全部转成 JPEG（低端机要好几个小时）。现在用到时才解码，后台线程先把视口周围一圈块解好，
// 走到新区域时块已经在内存里，不卡。主线程要的块还没解好就自己解（正在解的就等它）。
// 线程只碰这里自己的数组（换地图时整体换掉，代数不对的结果直接丢弃），不碰 gHDMap。
//
#define HD_PREFETCH_THREADS  3
#define HD_PREFETCH_MARGIN   1          // 视口外多解几圈块

enum { kPFNone = 0, kPFBusy = 1, kPFReady = 2, kPFTaken = 3 };

static struct
{
   SDL_Mutex      *pLock;
   SDL_Condition  *pWake, *pDone;
   SDL_Thread     *rgThread[HD_PREFETCH_THREADS];
   BOOL            fQuit;
   Uint32          dwGen;             // 换地图加一
   int             iMap, cols, rows;
   char            szArt[PAL_MAX_PATH];
   Uint8          *pState;            // 每块：kPF*
   SDL_Surface   **ppReady;           // 解好、还没交给主线程的块
   int             x0, y0, x1, y1;    // 想要的块范围（含），中心优先
} gHDPF;

static BOOL
VIDEO_GPU_HDPrefetchPick(
   int *piIndex
)
/*++ 持锁调用：挑一个想要范围内、还没解的块（离范围中心最近的优先）。 --*/
{
   int cx, cy, best = -1, bestD = 0x7FFFFFFF;
   int mx = (gHDPF.x0 + gHDPF.x1), my = (gHDPF.y0 + gHDPF.y1);
   if (gHDPF.pState == NULL) return FALSE;
   for (cy = gHDPF.y0; cy <= gHDPF.y1; cy++)
   {
      for (cx = gHDPF.x0; cx <= gHDPF.x1; cx++)
      {
         int i = cy * gHDPF.cols + cx, d;
         if (cx < 0 || cy < 0 || cx >= gHDPF.cols || cy >= gHDPF.rows || gHDPF.pState[i] != kPFNone) continue;
         d = SDL_abs(cx * 2 - mx) + SDL_abs(cy * 2 - my);
         if (d < bestD) { bestD = d; best = i; }
      }
   }
   if (best < 0) return FALSE;
   *piIndex = best;
   return TRUE;
}

static int SDLCALL
VIDEO_GPU_HDPrefetchThread(
   void *pData
)
{
   (void)pData;
   SDL_LockMutex(gHDPF.pLock);
   while (!gHDPF.fQuit)
   {
      int i;
      if (!VIDEO_GPU_HDPrefetchPick(&i))
      {
         SDL_WaitCondition(gHDPF.pWake, gHDPF.pLock);
         continue;
      }
      {
         Uint32       gen = gHDPF.dwGen;
         char         base[PAL_MAX_PATH];
         SDL_Surface *p;
         gHDPF.pState[i] = kPFBusy;
         SDL_snprintf(base, sizeof(base), "%s/map/%04d/%d_%d", gHDPF.szArt, gHDPF.iMap, i % gHDPF.cols, i / gHDPF.cols);
         SDL_UnlockMutex(gHDPF.pLock);
         p = VIDEO_GPU_HDLoadChunkFile(base, HD_CHUNK);
         SDL_LockMutex(gHDPF.pLock);
         if (gen == gHDPF.dwGen && gHDPF.pState != NULL)
         {
            gHDPF.ppReady[i] = p;           // 解坏了也是 NULL：主线程拿到 NULL 会自己再试一次
            gHDPF.pState[i] = kPFReady;
         }
         else if (p != NULL)
         {
            SDL_DestroySurface(p);
         }
         SDL_BroadcastCondition(gHDPF.pDone);
      }
   }
   SDL_UnlockMutex(gHDPF.pLock);
   return 0;
}

static VOID
VIDEO_GPU_HDPrefetchReset(
   VOID
)
/*++ 换地图（含卸载）：丢掉旧地图没取走的结果，按新地图建表。gHDMap 已经是新地图（或已卸载）。 --*/
{
   int i, n;
   if (gHDPF.pLock == NULL)
   {
      gHDPF.pLock = SDL_CreateMutex();
      gHDPF.pWake = SDL_CreateCondition();
      gHDPF.pDone = SDL_CreateCondition();
      if (gHDPF.pLock == NULL || gHDPF.pWake == NULL || gHDPF.pDone == NULL) return;
      for (i = 0; i < HD_PREFETCH_THREADS; i++)
      {
         gHDPF.rgThread[i] = SDL_CreateThread(VIDEO_GPU_HDPrefetchThread, "hd-prefetch", NULL);
      }
   }
   SDL_LockMutex(gHDPF.pLock);
   n = gHDPF.cols * gHDPF.rows;
   for (i = 0; gHDPF.ppReady != NULL && i < n; i++)
   {
      if (gHDPF.ppReady[i] != NULL) SDL_DestroySurface(gHDPF.ppReady[i]);
   }
   SDL_free(gHDPF.ppReady);
   SDL_free(gHDPF.pState);
   gHDPF.ppReady = NULL;
   gHDPF.pState = NULL;
   gHDPF.dwGen++;
   gHDPF.x0 = gHDPF.y0 = 0;
   gHDPF.x1 = gHDPF.y1 = -1;
   if (gHDMap.pExists != NULL)
   {
      gHDPF.iMap = gHDMap.iLoaded;
      gHDPF.cols = gHDMap.cols;
      gHDPF.rows = gHDMap.rows;
      SDL_strlcpy(gHDPF.szArt, gHD.szArt, sizeof(gHDPF.szArt));
      n = gHDPF.cols * gHDPF.rows;
      gHDPF.pState = (Uint8 *)SDL_malloc(n);
      gHDPF.ppReady = (SDL_Surface **)SDL_calloc(n, sizeof(SDL_Surface *));
      if (gHDPF.pState == NULL || gHDPF.ppReady == NULL)
      {
         SDL_free(gHDPF.pState);
         SDL_free(gHDPF.ppReady);
         gHDPF.pState = NULL;
         gHDPF.ppReady = NULL;
      }
      else
      {
         for (i = 0; i < n; i++) gHDPF.pState[i] = gHDMap.pExists[i] ? kPFNone : kPFTaken;   // 没有文件的块不解
      }
   }
   else
   {
      gHDPF.cols = gHDPF.rows = 0;
   }
   SDL_UnlockMutex(gHDPF.pLock);
}

static VOID
VIDEO_GPU_HDMapTrim(
   int x0,
   int y0,
   int x1,
   int y1
)
/*++
  解码后的整景图块 / 法线深度块原来换地图前一直留着：大地图 289 + 289 块、每块 1 MiB，走遍约 578 MiB（2026-12-14）。
  常驻（含后台解好没取的）超过 HD_CHUNK_BUDGET 块时，丢掉想要范围（x0..x1, y0..y1，已含预解码的一圈）再往外一圈以外的块，直到回到上限以内：
  地块早已裁进高清图集，用不着它们；图集重置或走回来时再解——整景图块标回「没解」，后台线程会先解好。
--*/
{
   int i, n, have = 0;
   if (gHDMap.ppChunks == NULL)
   {
      return;
   }
   n = gHDMap.cols * gHDMap.rows;
   SDL_LockMutex(gHDPF.pLock);
   for (i = 0; i < n; i++)
   {
      have += (gHDMap.ppChunks[i] != NULL) + (gHDMap.ppG != NULL && gHDMap.ppG[i] != NULL) +
              (gHDPF.ppReady != NULL && gHDPF.ppReady[i] != NULL);
   }
   for (i = 0; i < n && have > HD_CHUNK_BUDGET; i++)
   {
      int cx = i % gHDMap.cols, cy = i / gHDMap.cols;
      if (cx >= x0 - 1 && cx <= x1 + 1 && cy >= y0 - 1 && cy <= y1 + 1)
      {
         continue;
      }
      if (gHDPF.ppReady != NULL && gHDPF.ppReady[i] != NULL)     // 后台解好、主线程没来得及取（人已经走远）
      {
         SDL_DestroySurface(gHDPF.ppReady[i]);
         gHDPF.ppReady[i] = NULL;
         gHDPF.pState[i] = kPFNone;
         have--;
      }
      if (gHDMap.ppChunks[i] != NULL)
      {
         SDL_DestroySurface(gHDMap.ppChunks[i]);
         gHDMap.ppChunks[i] = NULL;
         have--;
         if (gHDPF.pState != NULL && gHDPF.pState[i] == kPFTaken)
         {
            gHDPF.pState[i] = kPFNone;
         }
      }
      if (gHDMap.ppG != NULL && gHDMap.ppG[i] != NULL)
      {
         SDL_DestroySurface(gHDMap.ppG[i]);
         gHDMap.ppG[i] = NULL;
         have--;
      }
   }
   SDL_UnlockMutex(gHDPF.pLock);
}

static VOID
VIDEO_GPU_HDPrefetchView(
   int vx,
   int vy
)
/*++ 每画一帧地图：按视口（原版像素，画布左上角）告诉后台线程要哪些块；常驻块太多时丢掉远处的。 --*/
{
   int s = gHD.iScale, x0, y0, x1, y1;
   if (gHDPF.pLock == NULL || gHDPF.pState == NULL || s == 0) return;
   x0 = (vx * s) / HD_CHUNK - HD_PREFETCH_MARGIN;
   y0 = (vy * s) / HD_CHUNK - HD_PREFETCH_MARGIN;
   x1 = ((vx + g_iCanvasW) * s) / HD_CHUNK + HD_PREFETCH_MARGIN;
   y1 = ((vy + g_iCanvasH) * s) / HD_CHUNK + HD_PREFETCH_MARGIN;
   SDL_LockMutex(gHDPF.pLock);
   if (x0 != gHDPF.x0 || y0 != gHDPF.y0 || x1 != gHDPF.x1 || y1 != gHDPF.y1)
   {
      gHDPF.x0 = x0; gHDPF.y0 = y0; gHDPF.x1 = x1; gHDPF.y1 = y1;
      SDL_BroadcastCondition(gHDPF.pWake);
   }
   SDL_UnlockMutex(gHDPF.pLock);
   VIDEO_GPU_HDMapTrim(x0, y0, x1, y1);
}

static SDL_Surface *
VIDEO_GPU_HDPrefetchTake(
   int  i,
   BOOL *pfHave
)
/*++ 主线程要第 i 块：后台解好了就拿走；正在解就等它；都没有就标成自己解（后台不再碰）。 --*/
{
   SDL_Surface *p = NULL;
   *pfHave = FALSE;
   if (gHDPF.pLock == NULL || gHDPF.pState == NULL) return NULL;
   SDL_LockMutex(gHDPF.pLock);
   while (gHDPF.pState != NULL && gHDPF.pState[i] == kPFBusy)
   {
      SDL_WaitCondition(gHDPF.pDone, gHDPF.pLock);
   }
   if (gHDPF.pState != NULL)
   {
      if (gHDPF.pState[i] == kPFReady)
      {
         p = gHDPF.ppReady[i];
         gHDPF.ppReady[i] = NULL;
         *pfHave = (p != NULL);
      }
      gHDPF.pState[i] = kPFTaken;
   }
   SDL_UnlockMutex(gHDPF.pLock);
   return p;
}

static SDL_Surface *
VIDEO_GPU_HDMapChunk(
   int cx,
   int cy
)
{
   int i = cy * gHDMap.cols + cx;
   if (cx < 0 || cy < 0 || cx >= gHDMap.cols || cy >= gHDMap.rows || !gHDMap.pExists[i])
   {
      return NULL;
   }
   if (gHDMap.ppChunks[i] == NULL)
   {
      BOOL fHave;
      if (SDL_GetTicks() < gHDMap.pqwRetry[i])
      {
         return NULL;                     // 刚读失败过：这段时间照原版画，到点再试
      }
      gHDMap.ppChunks[i] = VIDEO_GPU_HDPrefetchTake(i, &fHave);
      if (!fHave)
      {
         gHDMap.ppChunks[i] = VIDEO_GPU_HDLoadChunkFile(PAL_va(0, "%s/map/%04d/%d_%d", gHD.szArt, gHDMap.iLoaded, cx, cy), HD_CHUNK);
         gHD.dwChunkLoads++;
      }
      if (gHDMap.ppChunks[i] == NULL)
      {
         //
         // 换地图时登记过，文件是在的；读不出多半是一时的。原来 pExists 清零，换地图前这片都退回原版；
         // 改成隔 HD_RETRY_MS 再试（VIDEO_GPU_HDMapChunkSlot 下次再试）。
         //
         gHDMap.pqwRetry[i] = SDL_GetTicks() + HD_RETRY_MS;
         return NULL;
      }
      if (gHDMap.ppChunks[i] != NULL)
      {
         SDL_SetSurfaceBlendMode(gHDMap.ppChunks[i], SDL_BLENDMODE_NONE);
      }
   }
   return gHDMap.ppChunks[i];
}

static int
VIDEO_GPU_HDMapChunkSlot(
   int cx,
   int cy
)
/*++
  地图整景图块 (cx, cy) 在整景图块纹理里的槽；没有这块 / 这次没读出来返回 -1（这一片照填充地块高清版 / 原版画）。
  不在纹理里就解码（后台预解码多半已经解好）、挑一个空槽或最久没用的槽上传。换掉别的块前先把已排队的绘制画掉。
  2026-12-14 起地图地块直接从这里逐像素取色，不再按位置一块块裁进高清图集：原来每走几屏图集就满、整个清空，
  清空那一帧画面上所有地块和人物都要重拼重解（大地图走路卡顿），且块里一个透明像素就整块退回原版（墙边一条条原版）。
--*/
{
   int          i, k, best = -1;
   SDL_Surface *p;
   if (gHD.pChunkTex == NULL || gHDMap.pSlot == NULL || cx < 0 || cy < 0 || cx >= gHDMap.cols || cy >= gHDMap.rows)
   {
      return -1;
   }
   i = cy * gHDMap.cols + cx;
   if (gHDMap.pSlot[i] >= 0)
   {
      gHDMap.rgSlotUse[gHDMap.pSlot[i]] = ++gHDMap.dwUse;
      gHDMap.dwHits++;
      return gHDMap.pSlot[i];
   }
   p = VIDEO_GPU_HDMapChunk(cx, cy);
   if (p == NULL)
   {
      return -1;
   }
   for (k = 0; k < HD_CHUNK_SLOTS; k++)
   {
      if (gHDMap.rgSlotChunk[k] < 0)
      {
         best = k;
         break;
      }
      if (best < 0 || gHDMap.rgSlotUse[k] < gHDMap.rgSlotUse[best])
      {
         best = k;
      }
   }
   if (gHDMap.rgSlotChunk[best] >= 0)
   {
      VIDEO_GPU_FlushBatch();          // 已排队的绘制还引用着要换掉的块
      gHDMap.pSlot[gHDMap.rgSlotChunk[best]] = -1;
   }
   VIDEO_GPU_HDUpload(gHD.pChunkTex, p, (best % HD_CHUNK_SLOTS_X) * HD_CHUNK, (best / HD_CHUNK_SLOTS_X) * HD_CHUNK);
   gHDMap.rgSlotChunk[best] = i;
   gHDMap.pSlot[i] = (Sint8)best;
   gHDMap.rgSlotUse[best] = ++gHDMap.dwUse;
   gHD.dwLoads++;
   return best;
}

static VOID
VIDEO_GPU_HDPrepareRLE(
   LPCBITMAPRLE lpBitmapRLE,
   UINT         uiWidth,
   UINT         uiHeight,
   SDL_Surface *pDst,
   int          x,
   int          y
)
/*++
  DrawRLE 在加实例之前调用：地图地块按位置找；其它按指纹找（并导出）。找到就让下一个实例带上它。
--*/
{
   const BYTE *pRLE = lpBitmapRLE;
   size_t      len;
   Uint64      key;
   HDENTRY    *pEntry;

   gHD.fPending = FALSE;

   if (gHDMap.pBase != NULL && pDst == gHDMap.pTarget &&
       lpBitmapRLE >= gHDMap.pBase && lpBitmapRLE < gHDMap.pBase + gHDMap.len)
   {
      //
      // 地图地块：记下整块左上角的地图坐标，VIDEO_GPU_HDAddMapTile 按整景图块边界拆成几片、逐像素从整景图块取色。
      // 整景图透明处用填充地块高清版（大片沙地、水面、雪原有一张可平铺的高清版），按内容找。
      //
      if (pRLE[0] == 0x02 && pRLE[1] == 0x00 && pRLE[2] == 0x00 && pRLE[3] == 0x00)
      {
         pRLE += 4;
      }
      // 指纹混入地图号：同一块填充地块在不同地图里画得不同，按全局指纹存会互相串（2026-12-11 地图 225
      // 空地上出现别的地图的村庄碎块）。tools/produce_map.py fill_tiles 用同样的混法存
      pEntry = VIDEO_GPU_HDFind(VIDEO_GPU_HDHash(pRLE, VIDEO_GPU_HDRLELength(pRLE, uiWidth, uiHeight)) ^
         (0x9E3779B97F4A7C15ULL * (Uint64)(gHDMap.iLoaded + 1)), uiWidth, uiHeight, FALSE);
      gHD.fPending = TRUE;
      gHD.bPending = 2;
      gHD.fPendingFill = (pEntry != NULL);
      gHD.wPendingFillX = pEntry != NULL ? pEntry->x : 0;
      gHD.wPendingFillY = pEntry != NULL ? pEntry->y : 0;
      gHD.iPendingMX = x + gHDMap.vx;
      gHD.iPendingMY = y + gHDMap.vy;
      return;
   }

   if (pRLE[0] == 0x02 && pRLE[1] == 0x00 && pRLE[2] == 0x00 && pRLE[3] == 0x00)
   {
      pRLE += 4;
   }
   len = VIDEO_GPU_HDRLELength(pRLE, uiWidth, uiHeight);
   key = VIDEO_GPU_HDHash(pRLE, len);
   VIDEO_GPU_HDDump(key, "rle", pRLE, len, uiWidth, uiHeight);

   pEntry = VIDEO_GPU_HDFind(key, uiWidth, uiHeight, TRUE);
   if (pEntry != NULL)
   {
      gHD.fPending = TRUE;
      gHD.bPending = 1;
      gHD.wPendingX = pEntry->x;
      gHD.wPendingY = pEntry->y;
      gHD.wPendingPadX = pEntry->padX;
      gHD.wPendingPadY = pEntry->padY;
   }
}

static VOID
VIDEO_GPU_HDClear(
   SDL_GPUTexture *pTexture
)
{
   SDL_GPUColorTargetInfo target;
   SDL_zero(target);
   target.texture = pTexture;
   target.load_op = SDL_GPU_LOADOP_CLEAR;
   target.store_op = SDL_GPU_STOREOP_STORE;
   SDL_EndGPURenderPass(SDL_BeginGPURenderPass(VIDEO_GPU_Commands(), &target, 1, NULL));
}

static VOID
VIDEO_GPU_HDCopy(
   SDL_GPUTexture  *pSrc,
   const SDL_Rect  *pSrcRect,
   SDL_GPUTexture  *pDst,
   const SDL_Point *pDstPos
)
/*++
  按原版坐标复制一块高清副本（坐标乘倍数）。
--*/
{
   SDL_GPUTextureLocation source, destination;
   SDL_GPUCopyPass       *pCopyPass;
   int                    s = gHD.iScale;

   if (pSrc == NULL || pDst == NULL)
   {
      return;
   }
   SDL_zero(source);
   source.texture = pSrc;
   source.x = pSrcRect->x * s;
   source.y = pSrcRect->y * s;
   SDL_zero(destination);
   destination.texture = pDst;
   destination.x = pDstPos->x * s;
   destination.y = pDstPos->y * s;
   pCopyPass = SDL_BeginGPUCopyPass(VIDEO_GPU_Commands());
   SDL_CopyGPUTextureToTexture(pCopyPass, &source, &destination, pSrcRect->w * s, pSrcRect->h * s, 1, false);
   SDL_EndGPUCopyPass(pCopyPass);
}

static VOID
VIDEO_GPU_HDRunEffect(
   SDL_GPUTexture     *pTarget,
   SDL_GPUTexture     *pFirst,
   const EFFECTPARAMS *pParams
)
{
   SDL_GPUCommandBuffer         *pCommands = VIDEO_GPU_Commands();
   SDL_GPUColorTargetInfo        target;
   SDL_GPUTextureSamplerBinding  samplers[2];
   SDL_GPURenderPass            *pPass;
   HDEFFECTPARAMS                params;

   if (pTarget == NULL || pFirst == NULL)
   {
      return;
   }
   SDL_zero(params);
   params.base = *pParams;
   params.scale = gHD.iScale;

   SDL_zero(target);
   target.texture = pTarget;
   target.load_op = SDL_GPU_LOADOP_LOAD;
   target.store_op = SDL_GPU_STOREOP_STORE;
   samplers[0].texture = pFirst;
   samplers[0].sampler = gGPU.pNearestSampler;
   samplers[1].texture = pFirst;
   samplers[1].sampler = gGPU.pNearestSampler;

   SDL_PushGPUFragmentUniformData(pCommands, 0, &params, sizeof(params));
   pPass = SDL_BeginGPURenderPass(pCommands, &target, 1, NULL);
   SDL_BindGPUGraphicsPipeline(pPass, gHD.pEffectPipeline);
   SDL_BindGPUFragmentSamplers(pPass, 0, samplers, 2);
   SDL_DrawGPUPrimitives(pPass, 3, 1, 0, 0);
   SDL_EndGPURenderPass(pPass);
}

static VOID
VIDEO_GPU_HDLoadGlyphs(
   VOID
)
/*++
  读美术包里的高清字形图集与索引。没有就不用高清字。
--*/
{
   FILE        *fp = fopen(PAL_va(0, "%s/glyphs.tsv", gHD.szArt), "r");
   SDL_Surface *pRaw;
   unsigned     key, x, y, w, h;
   int          n = 0, i;

   if (fp == NULL)
   {
      return;
   }
   pRaw = HD_ImageLoad(PAL_va(0, "%s/glyphs.png", gHD.szArt));
   if (pRaw == NULL)
   {
      fclose(fp);
      return;
   }
   gHDGlyph.pSheet = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
   SDL_DestroySurface(pRaw);
   gHDGlyph.pTable = (HDGLYPH *)SDL_calloc(HD_GLYPH_KEYS, sizeof(HDGLYPH));
   if (gHDGlyph.pSheet == NULL || gHDGlyph.pTable == NULL)
   {
      fclose(fp);
      return;
   }
   //
   // 灰度图转成「白色 + 覆盖度」
   //
   for (i = 0; i < gHDGlyph.pSheet->h; i++)
   {
      BYTE *row = (BYTE *)gHDGlyph.pSheet->pixels + i * gHDGlyph.pSheet->pitch;
      int   j;
      for (j = 0; j < gHDGlyph.pSheet->w; j++)
      {
         row[j * 4 + 3] = row[j * 4];
         row[j * 4] = row[j * 4 + 1] = row[j * 4 + 2] = 255;
      }
   }
   SDL_SetSurfaceBlendMode(gHDGlyph.pSheet, SDL_BLENDMODE_NONE);
   while (fscanf(fp, "%x %u %u %u %u", &key, &x, &y, &w, &h) == 5)
   {
      if (key < HD_GLYPH_KEYS)
      {
         gHDGlyph.pTable[key].sx = (Uint16)x;
         gHDGlyph.pTable[key].sy = (Uint16)y;
         gHDGlyph.pTable[key].sw = (Uint16)w;
         gHDGlyph.pTable[key].sh = (Uint16)h;
         n++;
      }
   }
   fclose(fp);
   UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] %d glyphs\n", n);
}

static VOID
VIDEO_GPU_HDPrepareGlyph(
   DWORD dwKey,
   INT   iWidth,
   INT   iHeight,
   INT   iSrcX
)
/*++
  DrawGlyph 在加实例之前调用：有高清字就让下一个实例带上它（iSrcX 是这一条在原字里的起始列）。
--*/
{
   HDGLYPH *g;
   int      s = gHD.iScale, w = iWidth * s, h = iHeight * s;

   gHD.fPending = FALSE;
   if (gHDGlyph.pTable == NULL || dwKey >= HD_GLYPH_KEYS)
   {
      return;
   }
   g = &gHDGlyph.pTable[dwKey];
   if (g->sw != w || g->sh < h)
   {
      return;
   }
   if (g->epoch != gHD.dwEpoch)
   {
      SDL_Surface *pTile = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
      SDL_Rect     src = { g->sx, g->sy, w, h };
      if (pTile == NULL)
      {
         return;
      }
      SDL_BlitSurface(gHDGlyph.pSheet, &src, pTile, NULL);
      if (!VIDEO_GPU_HDPlaceOrReset(w, h, &g->ax, &g->ay))
      {
         SDL_DestroySurface(pTile);
         return;
      }
      VIDEO_GPU_HDUpload(gHD.pAtlas, pTile, g->ax, g->ay);
      SDL_DestroySurface(pTile);
      g->epoch = gHD.dwEpoch;
   }
   gHD.fPending = TRUE;
   gHD.bPending = 3;
   gHD.wPendingX = (Uint16)(g->ax + iSrcX * s);
   gHD.wPendingY = g->ay;
   gHDGlyph.dwHits++;
}

static SDL_Surface *
VIDEO_GPU_HDMapGChunk(
   int cx,
   int cy
)
{
   int i = cy * gHDMap.cols + cx;
   if (cx < 0 || cy < 0 || cx >= gHDMap.cols || cy >= gHDMap.rows || gHDMap.pExistsG == NULL || !gHDMap.pExistsG[i])
   {
      return NULL;
   }
   if (gHDMap.ppG[i] == NULL)
   {
      Uint64 *pRetry = &gHDMap.pqwRetry[gHDMap.cols * gHDMap.rows + i];
      if (SDL_GetTicks() < *pRetry)
      {
         return NULL;
      }
      gHDMap.ppG[i] = VIDEO_GPU_HDLoadChunkFile(PAL_va(0, "%s/map/%04d/g/%d_%d", gHD.szArt, gHDMap.iLoaded, cx, cy), HD_CHUNK);
      if (gHDMap.ppG[i] == NULL)
      {
         *pRetry = SDL_GetTicks() + HD_RETRY_MS;   // 同 VIDEO_GPU_HDMapChunk：读失败过会儿再试，不永久关掉这块的光影
         return NULL;
      }
      if (gHDMap.ppG[i] != NULL)
      {
         SDL_SetSurfaceBlendMode(gHDMap.ppG[i], SDL_BLENDMODE_NONE);
      }
   }
   return gHDMap.ppG[i];
}

static BOOL
VIDEO_GPU_HDUpdateGBuf(
   VOID
)
/*++
  当前视口的法线深度：视口或地图变了才从块里重新拼一张、上传。返回这一帧能否打光。
--*/
{
   int          s = gHD.iScale, w = SCREEN_WIDTH * s, h = SCREEN_HEIGHT * s;
   int          X0, Y0, cx, cy;
   SDL_Surface *pFrame;

   if (!gHDMap.fLit || !gHDMap.fSceneValid || gHD.pGBuf == NULL || (gpGlobals != NULL && gpGlobals->fInBattle))
   {
      return FALSE;
   }
   if (gHDMap.gbufMap == gHDMap.iLoaded && gHDMap.gbufVx == gHDMap.lastVx && gHDMap.gbufVy == gHDMap.lastVy)
   {
      return TRUE;
   }
   pFrame = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
   if (pFrame == NULL)
   {
      return FALSE;
   }
   SDL_FillSurfaceRect(pFrame, NULL, SDL_MapSurfaceRGBA(pFrame, 128, 128, 255, 0));
   X0 = gHDMap.lastVx * s;
   Y0 = gHDMap.lastVy * s;
   for (cy = SDL_max(0, Y0) / HD_CHUNK; cy <= (Y0 + h - 1) / HD_CHUNK; cy++)
   {
      for (cx = SDL_max(0, X0) / HD_CHUNK; cx <= (X0 + w - 1) / HD_CHUNK; cx++)
      {
         SDL_Surface *pChunk = VIDEO_GPU_HDMapGChunk(cx, cy);
         SDL_Rect     src, dst;
         if (pChunk == NULL)
         {
            continue;
         }
         src.x = SDL_max(X0, cx * HD_CHUNK) - cx * HD_CHUNK;
         src.y = SDL_max(Y0, cy * HD_CHUNK) - cy * HD_CHUNK;
         src.w = SDL_min(X0 + w, (cx + 1) * HD_CHUNK) - SDL_max(X0, cx * HD_CHUNK);
         src.h = SDL_min(Y0 + h, (cy + 1) * HD_CHUNK) - SDL_max(Y0, cy * HD_CHUNK);
         dst.x = SDL_max(X0, cx * HD_CHUNK) - X0;
         dst.y = SDL_max(Y0, cy * HD_CHUNK) - Y0;
         dst.w = src.w;
         dst.h = src.h;
         SDL_BlitSurface(pChunk, &src, pFrame, &dst);
      }
   }
   VIDEO_GPU_HDUpload(gHD.pGBuf, pFrame, 0, 0);
   SDL_free(gHDMap.pGBufCPU);
   gHDMap.pGBufCPU = (BYTE *)SDL_malloc(w * h * 4);
   if (gHDMap.pGBufCPU != NULL)
   {
      int y;
      for (y = 0; y < h; y++)
      {
         memcpy(gHDMap.pGBufCPU + y * w * 4, (BYTE *)pFrame->pixels + y * pFrame->pitch, w * 4);
      }
   }
   SDL_DestroySurface(pFrame);
   gHDMap.gbufMap = gHDMap.iLoaded;
   gHDMap.gbufVx = gHDMap.lastVx;
   gHDMap.gbufVy = gHDMap.lastVy;
   return TRUE;
}

static VOID
VIDEO_GPU_HDFillLightParams(
   HDPRESENTPARAMS *p
)
/*++
  打光参数：灯光从地图像素换算到高清屏幕像素；焦点深度取主角脚下的深度。
--*/
{
   int   s = gHD.iScale, i;
   static int iFixedTime = -2;   // SDLPAL_HD_TIME=<毫秒>：灯光动画时间钉死，自动截图逐像素对比用
   float t;
   BOOL  fNight = gHD.fNight || (gpGlobals != NULL && gpGlobals->fNightPalette);
   const HDCFG *c = &gHDMap.cfg[fNight ? 1 : 0];

   if (iFixedTime == -2)
   {
      const char *e = SDL_getenv("SDLPAL_HD_TIME");
      iFixedTime = (e != NULL && *e) ? SDL_atoi(e) : -1;
   }
   t = (float)(iFixedTime >= 0 ? (Uint64)iFixedTime : SDL_GetTicks()) / 1000.0f;

   p->light = 1;
   p->nlights = 0;
   p->focus[0] = 0.5f;
   if (gHDMap.pGBufCPU != NULL && gpGlobals != NULL)
   {
      int fx = SDL_clamp((int)gpGlobals->rgParty[0].x + g_iSafeX, 0, SCREEN_WIDTH - 1) * s;   // 主角是安全区坐标
      int fy = SDL_clamp((int)gpGlobals->rgParty[0].y + 4 + g_iSafeY, 0, SCREEN_HEIGHT - 1) * s;
      p->focus[0] = gHDMap.pGBufCPU[(fy * SCREEN_WIDTH * s + fx) * 4 + 3] / 255.0f;
   }
   p->focus[1] = c->dof;
   p->focus[2] = c->bloom;
   p->focus[3] = t;
   p->ambient[0] = c->ambient[0];
   p->ambient[1] = c->ambient[1];
   p->ambient[2] = c->ambient[2];
   p->ambient[3] = c->keyStrength;
   p->keyDir[0] = c->keyDir[0];
   p->keyDir[1] = c->keyDir[1];
   p->keyDir[2] = c->keyDir[2];
   //
   // 每帧按离画面中心的远近挑：灯 8 盏、光柱 3 道、窗光 3 块（一张大地图可以布很多）
   //
   {
      float cx = gHDMap.lastVx + SCREEN_WIDTH / 2.0f, cy = gHDMap.lastVy + SCREEN_HEIGHT / 2.0f;
      int   j, n;
      int   pickL[8], pickS[3], pickP[3], nL = 0, nS = 0, nP = 0;
      float best[32];
      for (n = 0; n < c->nLights; n++)
      {
         const HDLIGHT *L = &c->rgLights[n];
         float d = SDL_sqrtf((L->x - cx) * (L->x - cx) + (L->y - cy) * (L->y - cy)) - L->radius;
         if (d > 220.0f) continue;
         for (j = nL; j > 0 && best[j - 1] > d; j--) { if (j < 8) { best[j] = best[j - 1]; pickL[j] = pickL[j - 1]; } }
         if (j < 8) { best[j] = d; pickL[j] = n; if (nL < 8) nL++; }
      }
      for (n = 0; n < c->nShafts; n++)
      {
         const float *v = c->rgShaft[n];
         float mx = (v[0] + v[2]) * 0.5f, my = (v[1] + v[3]) * 0.5f, d = SDL_sqrtf((mx - cx) * (mx - cx) + (my - cy) * (my - cy));
         if (d > 260.0f) continue;
         for (j = nS; j > 0 && best[j - 1] > d; j--) { if (j < 3) { best[j] = best[j - 1]; pickS[j] = pickS[j - 1]; } }
         if (j < 3) { best[j] = d; pickS[j] = n; if (nS < 3) nS++; }
      }
      for (n = 0; n < c->nPatches; n++)
      {
         const float *v = c->rgPatch[n];
         float d = SDL_sqrtf((v[0] - cx) * (v[0] - cx) + (v[1] - cy) * (v[1] - cy));
         if (d > 260.0f) continue;
         for (j = nP; j > 0 && best[j - 1] > d; j--) { if (j < 3) { best[j] = best[j - 1]; pickP[j] = pickP[j - 1]; } }
         if (j < 3) { best[j] = d; pickP[j] = n; if (nP < 3) nP++; }
      }
      p->nlights = nL;
      for (i = 0; i < nL; i++)
      {
      const HDLIGHT *L = &c->rgLights[pickL[i]];
      p->lightPos[i][0] = (L->x - gHDMap.lastVx) * s;
      p->lightPos[i][1] = (L->y - gHDMap.lastVy) * s;
      p->lightPos[i][2] = L->z * s;
      p->lightPos[i][3] = L->radius * s;
      p->lightCol[i][0] = L->r;
      p->lightCol[i][1] = L->g;
      p->lightCol[i][2] = L->b;
      p->lightCol[i][3] = L->flicker;
      }
   for (i = 0; i < nS; i++)
   {
      const float *v = c->rgShaft[pickS[i]];
      p->shaftA[i][0] = (v[0] - gHDMap.lastVx) * s; p->shaftA[i][1] = (v[1] - gHDMap.lastVy) * s;
      p->shaftA[i][2] = (v[2] - gHDMap.lastVx) * s; p->shaftA[i][3] = (v[3] - gHDMap.lastVy) * s;
      p->shaftB[i][0] = v[4] * s; p->shaftB[i][1] = v[5] * s;
      p->shaftC[i][0] = v[6]; p->shaftC[i][1] = v[7]; p->shaftC[i][2] = v[8];
   }
   for (i = 0; i < nP; i++)
   {
      const float *v = c->rgPatch[pickP[i]];
      p->patchO[i][0] = (v[0] - gHDMap.lastVx) * s; p->patchO[i][1] = (v[1] - gHDMap.lastVy) * s;
      p->patchO[i][2] = v[6]; p->patchO[i][3] = v[7];
      p->patchUV[i][0] = v[2] * s; p->patchUV[i][1] = v[3] * s; p->patchUV[i][2] = v[4] * s; p->patchUV[i][3] = v[5] * s;
      p->patchC[i][0] = v[8]; p->patchC[i][1] = v[9]; p->patchC[i][2] = v[10];
   }
   p->counts[0] = (float)nS;
   p->counts[1] = (float)nP;
   }
   if (c->rays[7] > 0.0f)
   {
      float a = c->rays[0] * 3.14159265f / 180.0f;
      p->rays[0] = SDL_cosf(a); p->rays[1] = SDL_sinf(a);
      p->rays[2] = c->rays[1] * s; p->rays[3] = c->rays[3];
      p->raysC[0] = c->rays[4]; p->raysC[1] = c->rays[5]; p->raysC[2] = c->rays[6]; p->raysC[3] = c->rays[2];
   }
   else
   {
      p->rays[3] = 0.0f;
   }
}

//
// ---- 高清界面层 ----
// 与原版 320x200 画面无关的一张 RGBA 画布（高清分辨率），给现代战斗面板用：真半透明、渐变、细线、
// 任意字号的字。坐标一律按 1280x800 设计，内部乘 iScale/4。每次战斗界面刷新前清空（VIDEO_HDUI_Begin），
// 呈现时上传、在最终合成里盖在最上面；不在战斗里就不叠。
//

static struct
{
   SDL_Surface    *pSurf;
   SDL_GPUTexture *pTex;
   BOOL            fUsed;
   BOOL            fOverlay;         // 不在战斗里也要叠（对话框）
   BOOL            fBottom;          // 满屏画布：贴屏幕底边画（对话框、战斗底部面板），否则按安全区
   SDL_Surface    *pGlyphs;          // 界面字形图集：RGB 白、A 覆盖度
   struct { Uint16 x, y, w, h; } *pG;
   struct { Uint64 key; SDL_Surface *s; } cache[96];
   int             nCache;
} gHDUI;

static float VIDEO_HDUI_K(VOID) { return gHD.iScale / 4.0f; }

//
// 满屏画布：界面按 1280x800 设计的坐标放在安全区里（左右居中）；fBottom 时上下改为贴画布底边。
// 16:10 时偏移都是 0。
//
static int VIDEO_HDUI_OX(VOID) { return g_iSafeX * gHD.iScale; }
static int VIDEO_HDUI_OY(VOID) { return (gHDUI.fBottom ? SCREEN_HEIGHT - PAL_SAFE_HEIGHT : g_iSafeY) * gHD.iScale; }

VOID
VIDEO_HDUI_FromWindow(
   float  nx,
   float  ny,
   int   *px,
   int   *py
)
/*++
  触屏：窗口归一化坐标（画面铺满窗口）→ 高清画布像素。
--*/
{
   *px = (int)(nx * SCREEN_WIDTH * gHD.iScale);
   *py = (int)(ny * SCREEN_HEIGHT * gHD.iScale);
}

VOID
VIDEO_HDUI_ToCanvas(
   int  x,
   int  y,
   int *px,
   int *py
)
/*++
  1280x800 设计坐标 → 高清画布像素（按当前的贴底设置，和画图时一致）。
--*/
{
   float k = VIDEO_HDUI_K();
   *px = (int)(x * k) + VIDEO_HDUI_OX();
   *py = (int)(y * k) + VIDEO_HDUI_OY();
}

VOID
VIDEO_HDUI_SetBottom(
   BOOL fBottom
)
{
   gHDUI.fBottom = fBottom;
}

static VOID
VIDEO_HDUI_Init(
   VOID
)
{
   FILE        *fp;
   SDL_Surface *pRaw;
   unsigned     key, x, y, w, h;
   int          i, j;

   gHDUI.pSurf = SDL_CreateSurface(SCREEN_WIDTH * gHD.iScale, SCREEN_HEIGHT * gHD.iScale, SDL_PIXELFORMAT_RGBA32);
   gHDUI.pTex = VIDEO_GPU_CreateTexture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER,
      SCREEN_WIDTH * gHD.iScale, SCREEN_HEIGHT * gHD.iScale);
   fp = fopen(PAL_va(0, "%s/glyphs_ui.tsv", gHD.szArt), "r");
   pRaw = HD_ImageLoad(PAL_va(0, "%s/glyphs_ui.png", gHD.szArt));
   if (fp == NULL || pRaw == NULL || gHDUI.pSurf == NULL || gHDUI.pTex == NULL)
   {
      if (fp) fclose(fp);
      if (pRaw) SDL_DestroySurface(pRaw);
      return;
   }
   gHDUI.pGlyphs = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
   SDL_DestroySurface(pRaw);
   gHDUI.pG = SDL_calloc(0x10000, sizeof(*gHDUI.pG));
   if (gHDUI.pGlyphs == NULL || gHDUI.pG == NULL)
   {
      fclose(fp);
      return;
   }
   for (i = 0; i < gHDUI.pGlyphs->h; i++)
   {
      BYTE *row = (BYTE *)gHDUI.pGlyphs->pixels + i * gHDUI.pGlyphs->pitch;
      for (j = 0; j < gHDUI.pGlyphs->w; j++)
      {
         row[j * 4 + 3] = row[j * 4];
         row[j * 4] = row[j * 4 + 1] = row[j * 4 + 2] = 255;
      }
   }
   SDL_SetSurfaceBlendMode(gHDUI.pGlyphs, SDL_BLENDMODE_BLEND);
   while (fscanf(fp, "%x %u %u %u %u", &key, &x, &y, &w, &h) == 5)
   {
      if (key < 0x10000)
      {
         gHDUI.pG[key].x = x; gHDUI.pG[key].y = y; gHDUI.pG[key].w = w; gHDUI.pG[key].h = h;
      }
   }
   fclose(fp);
   SDL_SetSurfaceBlendMode(gHDUI.pSurf, SDL_BLENDMODE_NONE);
   UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] UI layer ready\n");
}

static VOID
VIDEO_HD_SettingsPath(
   char  *pszOut,
   size_t cb
)
{
   SDL_snprintf(pszOut, cb, "%s%shd_settings.txt", gConfig.pszSavePath ? gConfig.pszSavePath : "",
      (gConfig.pszSavePath && gConfig.pszSavePath[0] && gConfig.pszSavePath[SDL_strlen(gConfig.pszSavePath) - 1] != '/') ? "/" : "");
}

static VOID
VIDEO_HD_LoadSettings(
   VOID
)
/*++
  读玩家上次的画面设置（存档目录下 hd_settings.txt，一行一项 hd= crt= fx=）。没有就用默认：高清开、滤镜关、特效标准。
--*/
{
   char  szPath[PAL_MAX_PATH], szLine[64];
   FILE *fp;

   VIDEO_HD_SettingsPath(szPath, sizeof(szPath));
   fp = fopen(szPath, "r");
   if (fp == NULL) return;
   while (fgets(szLine, sizeof(szLine), fp) != NULL)
   {
      if (SDL_strncmp(szLine, "hd=", 3) == 0) gHD.fHidden = (SDL_atoi(szLine + 3) == 0);
      else if (SDL_strncmp(szLine, "crt=", 4) == 0) gHD.fCRT = (SDL_atoi(szLine + 4) != 0);
      else if (SDL_strncmp(szLine, "fx=", 3) == 0) gHD.iFX = SDL_clamp(SDL_atoi(szLine + 3), 0, 2);
   }
   fclose(fp);
   UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] settings loaded: hd=%d crt=%d fx=%d\n", gHD.fHidden ? 0 : 1, gHD.fCRT ? 1 : 0, gHD.iFX);
}

static VOID
VIDEO_HD_SaveSettings(
   VOID
)
{
   char  szPath[PAL_MAX_PATH];
   FILE *fp;

   if (gHD.fNoSave || !gHD.iScale) return;
   VIDEO_HD_SettingsPath(szPath, sizeof(szPath));
   fp = fopen(szPath, "w");
   if (fp == NULL) return;
   fprintf(fp, "hd=%d\ncrt=%d\nfx=%d\n", gHD.fHidden ? 0 : 1, gHD.fCRT ? 1 : 0, gHD.iFX);
   fclose(fp);
}

BOOL
VIDEO_HD_Shown(
   VOID
)
/*++
  高清画面是否正在显示（高清层可用且玩家没切到原版）。
--*/
{
   return gHD.iScale && !gHD.fHidden;
}

BOOL
VIDEO_HD_Available(
   VOID
)
{
   return gHD.iScale != 0;
}

VOID
VIDEO_HD_SetShown(
   BOOL fShown
)
/*++
  局内切换高清 / 原版画面（Tab 键、系统菜单）。原版画面 = 原版像素、原版菜单，和没装高清包时一样。
--*/
{
   gHD.fHidden = !fShown;
   UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] view: %s\n", fShown ? "HD" : "original");
   VIDEO_HD_SaveSettings();
}

BOOL
VIDEO_HDUI_Available(
   VOID
)
{
   return gHD.iScale && !gHD.fHidden && gHDUI.pSurf != NULL && gHDUI.pGlyphs != NULL;
}

VOID
VIDEO_HDUI_Begin(
   VOID
)
{
   if (!VIDEO_HDUI_Available()) return;
   SDL_FillSurfaceRect(gHDUI.pSurf, NULL, 0);
   gHDUI.fUsed = TRUE;
}

static void
VIDEO_HDUI_Blend(
   int    x,
   int    y,
   Uint32 rgba
)
{
   BYTE *p;
   int   a = rgba & 0xFF, ia;
   if (x < 0 || y < 0 || x >= gHDUI.pSurf->w || y >= gHDUI.pSurf->h || a == 0) return;
   p = (BYTE *)gHDUI.pSurf->pixels + y * gHDUI.pSurf->pitch + x * 4;
   ia = 255 - a;
   p[0] = (BYTE)((((rgba >> 24) & 0xFF) * a + p[0] * ia) / 255);
   p[1] = (BYTE)((((rgba >> 16) & 0xFF) * a + p[1] * ia) / 255);
   p[2] = (BYTE)((((rgba >> 8) & 0xFF) * a + p[2] * ia) / 255);
   p[3] = (BYTE)(a + p[3] * ia / 255);
}

static Uint32
VIDEO_HDUI_Lerp(
   Uint32 c0,
   Uint32 c1,
   float  t
)
{
   Uint32 r = 0;
   int    k;
   for (k = 0; k < 32; k += 8)
   {
      int a = (c0 >> k) & 0xFF, b = (c1 >> k) & 0xFF;
      r |= (Uint32)((int)(a + (b - a) * t + 0.5f) & 0xFF) << k;
   }
   return r;
}

VOID
VIDEO_HDUI_Rect(
   int    x,
   int    y,
   int    w,
   int    h,
   Uint32 rgba0,     // 0xRRGGBBAA，左（bVertical 时为上）
   Uint32 rgba1,     // 右（下）
   BOOL   bVertical,
   int    radius
)
/*++
  混合画一个渐变矩形（可圆角）。坐标按 1280x800 设计。
--*/
{
   float k = VIDEO_HDUI_K();
   int   X = (int)(x * k) + VIDEO_HDUI_OX(), Y = (int)(y * k) + VIDEO_HDUI_OY(), W = (int)(w * k), H = (int)(h * k), R = (int)(radius * k);
   int   i, j;
   if (!VIDEO_HDUI_Available() || W <= 0 || H <= 0) return;
   for (j = 0; j < H; j++)
   {
      for (i = 0; i < W; i++)
      {
         if (R > 0)
         {
            int cx = (i < R) ? R - i : (i >= W - R ? i - (W - R - 1) : 0);
            int cy = (j < R) ? R - j : (j >= H - R ? j - (H - R - 1) : 0);
            if (cx > 0 && cy > 0 && cx * cx + cy * cy > R * R) continue;
         }
         VIDEO_HDUI_Blend(X + i, Y + j, VIDEO_HDUI_Lerp(rgba0, rgba1, bVertical ? (float)j / SDL_max(H - 1, 1) : (float)i / SDL_max(W - 1, 1)));
      }
   }
}

VOID
VIDEO_HDUI_Frame(
   int    x,
   int    y,
   int    w,
   int    h,
   Uint32 rgba,
   int    radius,
   int    thickness
)
/*++
  圆角矩形描边（thickness 为高清像素）。
--*/
{
   float k = VIDEO_HDUI_K();
   int   X = (int)(x * k) + VIDEO_HDUI_OX(), Y = (int)(y * k) + VIDEO_HDUI_OY(), W = (int)(w * k), H = (int)(h * k), R = (int)(radius * k);
   int   i, j;
   if (!VIDEO_HDUI_Available()) return;
   for (j = 0; j < H; j++)
   {
      for (i = 0; i < W; i++)
      {
         int  edge = (i < thickness || j < thickness || i >= W - thickness || j >= H - thickness);
         if (R > 0)
         {
            int cx = (i < R) ? R - i : (i >= W - R ? i - (W - R - 1) : 0);
            int cy = (j < R) ? R - j : (j >= H - R ? j - (H - R - 1) : 0);
            if (cx > 0 && cy > 0)
            {
               int d2 = cx * cx + cy * cy;
               if (d2 > R * R) continue;
               edge = d2 >= (R - thickness) * (R - thickness);
            }
         }
         if (edge) VIDEO_HDUI_Blend(X + i, Y + j, rgba);
      }
   }
}

static SDL_Surface *
VIDEO_HDUI_Picture(
   Uint64 key
)
{
   int          i;
   SDL_Surface *pRaw;
   for (i = 0; i < gHDUI.nCache; i++)
   {
      if (gHDUI.cache[i].key == key) return gHDUI.cache[i].s;
   }
   pRaw = HD_ImageLoad(PAL_va(0, "%s/%016llx.png", gHD.szArt, (unsigned long long)key));
   if (pRaw == NULL) return NULL;
   if (gHDUI.nCache < 96)
   {
      gHDUI.cache[gHDUI.nCache].key = key;
      gHDUI.cache[gHDUI.nCache].s = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
      SDL_SetSurfaceBlendMode(gHDUI.cache[gHDUI.nCache].s, SDL_BLENDMODE_BLEND);
      SDL_DestroySurface(pRaw);
      return gHDUI.cache[gHDUI.nCache++].s;
   }
   SDL_DestroySurface(pRaw);
   return NULL;
}

VOID
VIDEO_HDUI_SetOverlay(
   BOOL fOn
)
/*++
  对话框等：不在战斗里也把界面层叠上去。关掉时清空界面层。
--*/
{
   gHDUI.fOverlay = fOn;
   if (!fOn && gHDUI.pSurf != NULL)
   {
      SDL_FillSurfaceRect(gHDUI.pSurf, NULL, 0);
   }
}

BOOL
VIDEO_HDUI_ImageFile(
   const char  *pszName,
   int          x,
   int          y,
   int          w,
   int          h
)
/*++
  画美术包 ui/ 目录下的一张界面素材（如对话框面板），缩放到 w x h（设计坐标）。按名字 + 尺寸缓存缩放结果。
--*/
{
   float        k = VIDEO_HDUI_K();
   SDL_Rect     dst;
   Uint64       key;
   SDL_Surface *pPic = NULL;
   int          i;
   char         id[160];
   if (!VIDEO_HDUI_Available() || pszName == NULL) return FALSE;
   dst.x = (int)(x * k); dst.y = (int)(y * k); dst.w = (int)(w * k); dst.h = (int)(h * k);
   dst.x += VIDEO_HDUI_OX(); dst.y += VIDEO_HDUI_OY();
   SDL_snprintf(id, sizeof(id), "ui/%s@%dx%d", pszName, dst.w, dst.h);
   key = VIDEO_GPU_HDHash((const BYTE *)id, (int)SDL_strlen(id)) ^ 0x5549000000000000ULL;
   for (i = 0; i < gHDUI.nCache; i++)
   {
      if (gHDUI.cache[i].key == key) { pPic = gHDUI.cache[i].s; break; }
   }
   if (pPic == NULL)
   {
      SDL_Surface *pRaw = HD_ImageLoad(PAL_va(0, "%s/ui/%s", gHD.szArt, pszName));
      SDL_Surface *pConv;
      if (pRaw == NULL || gHDUI.nCache >= 96)
      {
         if (pRaw) SDL_DestroySurface(pRaw);
         return FALSE;
      }
      pConv = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
      SDL_DestroySurface(pRaw);
      pPic = SDL_CreateSurface(dst.w, dst.h, SDL_PIXELFORMAT_RGBA32);
      SDL_SetSurfaceBlendMode(pConv, SDL_BLENDMODE_NONE);
      SDL_BlitSurfaceScaled(pConv, NULL, pPic, NULL, SDL_SCALEMODE_LINEAR);
      SDL_DestroySurface(pConv);
      SDL_SetSurfaceBlendMode(pPic, SDL_BLENDMODE_BLEND);
      gHDUI.cache[gHDUI.nCache].key = key;
      gHDUI.cache[gHDUI.nCache++].s = pPic;
   }
   SDL_BlitSurface(pPic, NULL, gHDUI.pSurf, &dst);
   return TRUE;
}

BOOL
VIDEO_HDUI_Panel(
   int x,
   int y,
   int w,
   int h,
   int c
)
/*++
  界面层画一块国风面板（设计坐标，角 c 设计像素）。按尺寸缓存。素材缺失返回 FALSE（调用方退回旧画法）。
--*/
{
   float        k = VIDEO_HDUI_K();
   SDL_Rect     dst;
   Uint64       key;
   SDL_Surface *pPic = NULL;
   int          i;
   char         id[96];
   if (!VIDEO_HDUI_Available()) return FALSE;
   dst.x = (int)(x * k) + VIDEO_HDUI_OX(); dst.y = (int)(y * k) + VIDEO_HDUI_OY();
   dst.w = (int)(w * k); dst.h = (int)(h * k);
   SDL_snprintf(id, sizeof(id), "panel9@%dx%d/%d", dst.w, dst.h, (int)(c * k));
   key = VIDEO_GPU_HDHash((const BYTE *)id, (int)SDL_strlen(id)) ^ 0x5549000000000000ULL;
   for (i = 0; i < gHDUI.nCache; i++)
   {
      if (gHDUI.cache[i].key == key) { pPic = gHDUI.cache[i].s; break; }
   }
   if (pPic == NULL)
   {
      if (gHDUI.nCache >= 96) return FALSE;
      pPic = VIDEO_HD_BuildPanel(dst.w, dst.h, (int)(c * k));
      if (pPic == NULL) return FALSE;
      SDL_SetSurfaceBlendMode(pPic, SDL_BLENDMODE_BLEND);
      gHDUI.cache[gHDUI.nCache].key = key;
      gHDUI.cache[gHDUI.nCache++].s = pPic;
   }
   SDL_BlitSurface(pPic, NULL, gHDUI.pSurf, &dst);
   return TRUE;
}

static SDL_Surface *
VIDEO_HDUI_UIImage(
   const char *pszName
)
/*++
  读美术包 ui/ 下的一张素材（RGBA32，原尺寸），按名字缓存。没有返回 NULL。
--*/
{
   static struct { char name[32]; SDL_Surface *s; } cache[8];
   static int n = 0;
   SDL_Surface *pRaw, *pS;
   int          i;
   for (i = 0; i < n; i++) if (SDL_strcmp(cache[i].name, pszName) == 0) return cache[i].s;
   if (n >= 8) return NULL;
   pRaw = HD_ImageLoad(PAL_va(0, "%s/ui/%s", gHD.szArt, pszName));
   if (pRaw == NULL) return NULL;
   pS = SDL_ConvertSurface(pRaw, SDL_PIXELFORMAT_RGBA32);
   SDL_DestroySurface(pRaw);
   if (pS == NULL) return NULL;
   SDL_SetSurfaceBlendMode(pS, SDL_BLENDMODE_BLEND);
   SDL_strlcpy(cache[n].name, pszName, sizeof(cache[n].name));
   cache[n++].s = pS;
   return pS;
}

BOOL
VIDEO_HDUI_Bar(
   int         x,
   int         y,
   int         w,
   int         h,
   int         num,
   int         den,
   const char *pszFill
)
/*++
  国风进度条（2026-12-11）：ui/bar_groove.png 铜边漆槽（横向三段拉伸，两端 h 宽不变形）+ ui/<pszFill> 填充
  （按比例截取素材、两端圆头）。素材见 tools/make_bars.py（高 48，槽内边距 9）。素材缺失返回 FALSE。
--*/
{
   float        k = VIDEO_HDUI_K();
   SDL_Surface *pG = VIDEO_HDUI_UIImage("bar_groove.png"), *pF = VIDEO_HDUI_UIImage(pszFill), *pT;
   int          X, Y, Wd, Hd, cap, ri, fw, fh, i, j;
   if (!VIDEO_HDUI_Available() || pG == NULL || pF == NULL || w <= 0 || h <= 0) return FALSE;
   X = (int)(x * k) + VIDEO_HDUI_OX(); Y = (int)(y * k) + VIDEO_HDUI_OY();
   Wd = (int)(w * k); Hd = (int)(h * k);
   cap = SDL_min(Hd, Wd / 2);
   {
      SDL_Rect s0 = { 0, 0, pG->h, pG->h }, d0 = { X, Y, cap, Hd };
      SDL_Rect s1 = { pG->h, 0, pG->w - 2 * pG->h, pG->h }, d1 = { X + cap, Y, Wd - 2 * cap, Hd };
      SDL_Rect s2 = { pG->w - pG->h, 0, pG->h, pG->h }, d2 = { X + Wd - cap, Y, cap, Hd };
      SDL_BlitSurfaceScaled(pG, &s0, gHDUI.pSurf, &d0, SDL_SCALEMODE_LINEAR);
      if (d1.w > 0) SDL_BlitSurfaceScaled(pG, &s1, gHDUI.pSurf, &d1, SDL_SCALEMODE_LINEAR);
      SDL_BlitSurfaceScaled(pG, &s2, gHDUI.pSurf, &d2, SDL_SCALEMODE_LINEAR);
   }
   if (den <= 0 || num <= 0) return TRUE;
   if (num > den) num = den;
   ri = (Hd * 9 + 47) / 48;
   fh = Hd - 2 * ri;
   fw = (int)((long long)(Wd - 2 * ri) * num / den);
   if (fw < fh) fw = SDL_min(fh, Wd - 2 * ri);      // 剩一点也画成一颗圆点，看得出还有
   if (fw <= 0 || fh <= 0) return TRUE;
   pT = SDL_CreateSurface(fw, fh, SDL_PIXELFORMAT_RGBA32);
   if (pT == NULL) return TRUE;
   {
      SDL_Rect s = { 0, 0, SDL_max(1, pF->w * fw / SDL_max(1, Wd - 2 * ri)), pF->h };
      SDL_SetSurfaceBlendMode(pF, SDL_BLENDMODE_NONE);
      SDL_BlitSurfaceScaled(pF, &s, pT, NULL, SDL_SCALEMODE_LINEAR);
      SDL_SetSurfaceBlendMode(pF, SDL_BLENDMODE_BLEND);
   }
   // 两端圆头：按到端点圆心的距离给透明度（1 像素软边）
   {
      float r = fh / 2.0f;
      for (j = 0; j < fh; j++)
      {
         BYTE *row = (BYTE *)pT->pixels + j * pT->pitch;
         float dy = j + 0.5f - r;
         for (i = 0; i < fw; i++)
         {
            float cx = (i + 0.5f < r) ? r : ((i + 0.5f > fw - r) ? fw - r : i + 0.5f);
            float dx = i + 0.5f - cx, d = SDL_sqrtf(dx * dx + dy * dy), a = r - d + 0.5f;
            if (a < 1.0f) row[i * 4 + 3] = (BYTE)(row[i * 4 + 3] * (a < 0 ? 0 : a));
         }
      }
   }
   SDL_SetSurfaceBlendMode(pT, SDL_BLENDMODE_BLEND);
   {
      SDL_Rect d = { X + ri, Y + ri, fw, fh };
      SDL_BlitSurface(pT, NULL, gHDUI.pSurf, &d);
   }
   SDL_DestroySurface(pT);
   return TRUE;
}

BOOL
VIDEO_HDUI_FaceRLE(
   LPCBITMAPRLE lpBitmapRLE,
   int          cx,
   int          bottom,
   int          h
)
/*++
  对话头像：有补过头顶的版本（ui/face/<键>.png，tools/outpaint_faces.py）就用它——原图部分保持高 h、底边对齐 bottom、
  水平居中于 cx，补出的头顶向上多出来；没有就画原头像。
--*/
{
   static struct { Uint64 key; int w, h; } sz[128];
   static int  nsz = 0;
   const BYTE *pRLE = lpBitmapRLE;
   int         rw, rh, i, fw = 0, fh = 0;
   Uint64      key;
   if (!VIDEO_HDUI_Available() || pRLE == NULL) return FALSE;
   rw = PAL_RLEGetWidth(lpBitmapRLE);
   rh = PAL_RLEGetHeight(lpBitmapRLE);
   if (rw <= 0 || rh <= 0) return FALSE;
   if (pRLE[0] == 0x02 && pRLE[1] == 0x00 && pRLE[2] == 0x00 && pRLE[3] == 0x00) pRLE += 4;
   key = VIDEO_GPU_HDHash(pRLE, VIDEO_GPU_HDRLELength(pRLE, rw, rh));
   for (i = 0; i < nsz; i++)
   {
      if (sz[i].key == key) { fw = sz[i].w; fh = sz[i].h; break; }
   }
   if (i == nsz)
   {
      SDL_Surface *r = HD_ImageLoad(PAL_va(0, "%s/ui/face/%016llx.png", gHD.szArt, (unsigned long long)key));
      if (r != NULL) { fw = r->w; fh = r->h; SDL_DestroySurface(r); }
      if (nsz < 128) { sz[nsz].key = key; sz[nsz].w = fw; sz[nsz].h = fh; nsz++; }
   }
   if (fw > 0 && fh > 0)
   {
      float k = (float)h / (float)(rh * 4);        // 高清头像是原图 4 倍
      int   dw = (int)(fw * k), dh = (int)(fh * k);
      {
         // 文件名放自己的缓冲：VIDEO_HDUI_ImageFile 里拼路径也用 PAL_va(0, …)，共用缓冲会把文件名冲掉
         char name[64];
         SDL_snprintf(name, sizeof(name), "face/%016llx.png", (unsigned long long)key);
         return VIDEO_HDUI_ImageFile(name, cx - dw / 2, bottom - dh, dw, dh);
      }
   }
   rw = rw * h / rh;
   return VIDEO_HDUI_ImageRLE(lpBitmapRLE, cx - rw / 2, bottom - h, rw, h);
}

BOOL
VIDEO_HDUI_ImageRLE(
   LPCBITMAPRLE lpBitmapRLE,
   int          x,
   int          y,
   int          w,
   int          h
)
/*++
  画一张原版 RLE 位图对应的高清图（按内容指纹找），缩放到 w x h（设计坐标）。没有高清图返回 FALSE。
--*/
{
   const BYTE  *pRLE = lpBitmapRLE;
   SDL_Surface *pPic;
   float        k = VIDEO_HDUI_K();
   SDL_Rect     dst;
   if (!VIDEO_HDUI_Available() || pRLE == NULL) return FALSE;
   if (pRLE[0] == 0x02 && pRLE[1] == 0x00 && pRLE[2] == 0x00 && pRLE[3] == 0x00) pRLE += 4;
   pPic = VIDEO_HDUI_Picture(VIDEO_GPU_HDHash(pRLE, VIDEO_GPU_HDRLELength(pRLE, PAL_RLEGetWidth(lpBitmapRLE),
      PAL_RLEGetHeight(lpBitmapRLE))));
   dst.x = (int)(x * k); dst.y = (int)(y * k); dst.w = (int)(w * k); dst.h = (int)(h * k);
   dst.x += VIDEO_HDUI_OX(); dst.y += VIDEO_HDUI_OY();
   if (pPic == NULL)
   {
      //
      // 没有高清图（如道具图还没重绘）：用当前调色板把原图解出来放大，保证不缺图
      //
      SDL_Surface *pTmp;
      SDL_Color   *pal = VIDEO_GetPalette();
      int          bw = PAL_RLEGetWidth(lpBitmapRLE), bh = PAL_RLEGetHeight(lpBitmapRLE), i = 0, n = bw * bh;
      const BYTE  *p = pRLE + 4;
      Uint32      *px;
      if (bw <= 0 || bh <= 0 || pal == NULL) return FALSE;
      pTmp = SDL_CreateSurface(bw, bh, SDL_PIXELFORMAT_RGBA32);
      if (pTmp == NULL) return FALSE;
      px = (Uint32 *)pTmp->pixels;
      SDL_memset(pTmp->pixels, 0, pTmp->pitch * bh);
      while (i < n)
      {
         BYTE T = *p++;
         if ((T & 0x80) && T <= 0x80 + bw)
         {
            i += T - 0x80;
         }
         else
         {
            int j;
            for (j = 0; j < T && i < n; j++, i++)
            {
               SDL_Color c = pal[*p++];
               ((Uint8 *)&px[(i / bw) * (pTmp->pitch / 4) + i % bw])[0] = c.r;
               ((Uint8 *)&px[(i / bw) * (pTmp->pitch / 4) + i % bw])[1] = c.g;
               ((Uint8 *)&px[(i / bw) * (pTmp->pitch / 4) + i % bw])[2] = c.b;
               ((Uint8 *)&px[(i / bw) * (pTmp->pitch / 4) + i % bw])[3] = 255;
            }
         }
      }
      SDL_SetSurfaceBlendMode(pTmp, SDL_BLENDMODE_BLEND);
      SDL_BlitSurfaceScaled(pTmp, NULL, gHDUI.pSurf, &dst, SDL_SCALEMODE_NEAREST);
      SDL_DestroySurface(pTmp);
      return TRUE;
   }
   SDL_SetSurfaceBlendMode(pPic, SDL_BLENDMODE_BLEND);
   SDL_BlitSurfaceScaled(pPic, NULL, gHDUI.pSurf, &dst, SDL_SCALEMODE_LINEAR);
   return TRUE;
}

int
VIDEO_HDUI_TextWidth(
   LPCWSTR lpszText,
   int     size
)
{
   int w = 0;
   for (; lpszText && *lpszText; lpszText++)
   {
      w += (*lpszText < 0x100) ? size / 2 : size;
   }
   return w;
}

int
VIDEO_HDUI_Text(
   LPCWSTR lpszText,
   int     x,
   int     y,
   int     size,
   Uint32  rgba,
   BOOL    fShadow,
   int     align    // 0 左，1 居中，2 右
)
/*++
  用界面字形画一行字（设计坐标，size 为字高）。返回宽度。
--*/
{
   float k = VIDEO_HDUI_K();
   int   w = VIDEO_HDUI_TextWidth(lpszText, size), cx;
   if (!VIDEO_HDUI_Available() || lpszText == NULL) return 0;
   if (align == 1) x -= w / 2;
   else if (align == 2) x -= w;
   if (fShadow)
   {
      VIDEO_HDUI_Text(lpszText, x + 2, y + 2, size, 0x00000000 | ((rgba & 0xFF) * 3 / 4), FALSE, 0);
   }
   SDL_SetSurfaceColorMod(gHDUI.pGlyphs, (rgba >> 24) & 0xFF, (rgba >> 16) & 0xFF, (rgba >> 8) & 0xFF);
   SDL_SetSurfaceAlphaMod(gHDUI.pGlyphs, rgba & 0xFF);
   SDL_SetSurfaceBlendMode(gHDUI.pSurf, SDL_BLENDMODE_NONE);
   cx = x;
   for (; *lpszText; lpszText++)
   {
      WCHAR    c = *lpszText;
      int      adv = (c < 0x100) ? size / 2 : size;
      if (c < 0x10000 && gHDUI.pG[c].w)
      {
         SDL_Rect src = { gHDUI.pG[c].x, gHDUI.pG[c].y, gHDUI.pG[c].w, gHDUI.pG[c].h };
         SDL_Rect dst = { (int)(cx * k) + VIDEO_HDUI_OX(), (int)(y * k) + VIDEO_HDUI_OY(), (int)(adv * k), (int)(size * k) };
         SDL_BlitSurfaceScaled(gHDUI.pGlyphs, &src, gHDUI.pSurf, &dst, SDL_SCALEMODE_LINEAR);
      }
      cx += adv;
   }
   SDL_SetSurfaceColorMod(gHDUI.pGlyphs, 255, 255, 255);
   SDL_SetSurfaceAlphaMod(gHDUI.pGlyphs, 255);
   return w;
}

static BOOL
VIDEO_HDUI_Upload(
   VOID
)
/*++
  呈现时调用：在战斗里且画过界面就上传，返回是否要叠。
--*/
{
   if (!gHDUI.fUsed || gHDUI.pTex == NULL || gpGlobals == NULL || !(gpGlobals->fInBattle || gHDUI.fOverlay))
   {
      gHDUI.fUsed = FALSE;
      return FALSE;
   }
   VIDEO_GPU_HDUpload(gHDUI.pTex, gHDUI.pSurf, 0, 0);
   return TRUE;
}

static VOID
VIDEO_GPU_HDWriteImage(
   GPUSURFACE *pEntry,
   const BYTE *pIndices,
   int         x,
   int         y,
   BOOL        fClampEdges
)
/*++
  整幅画（战斗背景、插画）：有高清图就整张换上，没有就把副本清成「看原版」。
  pIndices 是 320x200 的原图（按它的指纹找高清图），画在原版坐标 (x, y)；满屏画布时画外的部分
  fClampEdges 就用高清图边缘像素向外延伸，否则留「看原版」（原版层那里是 0 号色）。
--*/
{
   SDL_Surface *pRGBA = NULL;
   int          s = gHD.iScale;

   if (pEntry->pHD == NULL)
   {
      return;
   }
   if (pEntry->pSurface->w == SCREEN_WIDTH && pEntry->pSurface->h == SCREEN_HEIGHT)
   {
      Uint64   key = VIDEO_GPU_HDHash(pIndices, PARTIAL_WIDTH * PARTIAL_HEIGHT);
      HDENTRY *pSlot = gHD.pEntries ? VIDEO_GPU_HDSlot(key) : NULL;

      VIDEO_GPU_HDDump(key, "fbp", pIndices, PARTIAL_WIDTH * PARTIAL_HEIGHT, PARTIAL_WIDTH, PARTIAL_HEIGHT);
      if (pSlot != NULL && pSlot->key == key && pSlot->state == kHDFile)
      {
         //
         // 满屏画布比原图大时，先找 AI 向四周扩画过的宽图 <指纹>_wide.png（480x240 原版像素，原图在中间、
         // 左右各多 80、上下各多 20，tools/outpaint_fbp.py 生成），按原图位置对齐铺满；超出宽图的再边缘延伸
         //
         if (SCREEN_WIDTH > PARTIAL_WIDTH || SCREEN_HEIGHT > PARTIAL_HEIGHT)
         {
            SDL_Surface *pWide = VIDEO_GPU_HDLoadPictureEx(key, "_wide", 480 * s, 240 * s);
            if (pWide != NULL)
            {
               SDL_Surface *pBig = SDL_CreateSurface(SCREEN_WIDTH * s, SCREEN_HEIGHT * s, SDL_PIXELFORMAT_RGBA32);
               if (pBig != NULL)
               {
                  int X = (x - 80) * s, Y = (y - 20) * s, j, i;
                  for (j = 0; j < pBig->h; j++)
                  {
                     const Uint32 *pSrc = (const Uint32 *)((const BYTE *)pWide->pixels +
                        SDL_clamp(j - Y, 0, pWide->h - 1) * pWide->pitch);
                     Uint32 *pDst = (Uint32 *)((BYTE *)pBig->pixels + j * pBig->pitch);
                     for (i = 0; i < pBig->w; i++)
                     {
                        pDst[i] = pSrc[SDL_clamp(i - X, 0, pWide->w - 1)];
                     }
                  }
                  VIDEO_GPU_HDUpload(pEntry->pHD, pBig, 0, 0);
                  SDL_DestroySurface(pBig);
                  SDL_DestroySurface(pWide);
                  gHD.dwHits++;
                  return;
               }
               SDL_DestroySurface(pWide);
            }
         }
         pRGBA = VIDEO_GPU_HDLoadPicture(key, PARTIAL_WIDTH * s, PARTIAL_HEIGHT * s);
      }
   }
   if (pRGBA != NULL && (pRGBA->w != SCREEN_WIDTH * s || pRGBA->h != SCREEN_HEIGHT * s))
   {
      //
      // 画布比原图大：原图放进 (x, y)，四周按 fClampEdges 延伸或留空
      //
      SDL_Surface *pBig = SDL_CreateSurface(SCREEN_WIDTH * s, SCREEN_HEIGHT * s, SDL_PIXELFORMAT_RGBA32);
      if (pBig != NULL)
      {
         int pw = pRGBA->w, ph = pRGBA->h, X = x * s, Y = y * s, j, i;
         SDL_memset(pBig->pixels, 0, pBig->pitch * pBig->h);
         for (j = 0; j < pBig->h; j++)
         {
            int          sy = j - Y;
            Uint32      *pDst = (Uint32 *)((BYTE *)pBig->pixels + j * pBig->pitch);
            const Uint32 *pSrc;
            if (!fClampEdges && (sy < 0 || sy >= ph)) continue;
            pSrc = (const Uint32 *)((const BYTE *)pRGBA->pixels + SDL_clamp(sy, 0, ph - 1) * pRGBA->pitch);
            for (i = 0; i < pBig->w; i++)
            {
               int sx = i - X;
               if (sx >= 0 && sx < pw) pDst[i] = pSrc[sx];
               else if (fClampEdges) pDst[i] = pSrc[SDL_clamp(sx, 0, pw - 1)];
            }
         }
      }
      SDL_DestroySurface(pRGBA);
      pRGBA = pBig;
   }
   if (pRGBA != NULL)
   {
      VIDEO_GPU_HDUpload(pEntry->pHD, pRGBA, 0, 0);
      SDL_DestroySurface(pRGBA);
      gHD.dwHits++;
   }
   else
   {
      VIDEO_GPU_HDClear(pEntry->pHD);
   }
}

static VOID
VIDEO_GPU_HDDrawBatch(
   SDL_GPUCommandBuffer *pCommands,
   SDL_GPUCopyPass      *pCopyPass,
   Uint32                uiRingOffset
)
/*++
  FlushBatch 的高清部分，分两段调用：pCopyPass 非空时把高清实例传上去、拷阴影要读的区域；
  pCopyPass 为空时把这批实例画进目标的高清副本。
--*/
{
   GPUSURFACE *pTarget = gGPU.pBatchTarget;
   int         s = gHD.iScale, i;
   Uint32      uiBytes = gGPU.nInstances * sizeof(GPUHDINSTANCE);

   if (pTarget == NULL || pTarget->pHD == NULL || gGPU.nInstances == 0)
   {
      return;
   }

   if (pCopyPass != NULL)
   {
      SDL_GPUTransferBufferLocation location;
      SDL_GPUBufferRegion           region;
      BOOL                          fWrap = (gHD.uiVertexOffset + uiBytes > VERTEX_RING);

      if (fWrap)
      {
         gHD.uiVertexOffset = 0;
      }
      location.transfer_buffer = gGPU.pRing;
      location.offset = uiRingOffset;
      region.buffer = gHD.pVertexBuffer;
      region.offset = gHD.uiVertexOffset;
      region.size = uiBytes;
      SDL_UploadToGPUBuffer(pCopyPass, &location, &region, fWrap);

      for (i = 0; i < gGPU.nShadowAreas; i++)
      {
         const SDL_Rect        *pArea = &gGPU.rgShadowAreas[i];
         SDL_GPUTextureLocation source, destination;

         SDL_zero(source);
         source.texture = pTarget->pHD;
         source.x = pArea->x * s;
         source.y = pArea->y * s;
         destination = source;
         destination.texture = gHD.pScratch;
         SDL_CopyGPUTextureToTexture(pCopyPass, &source, &destination, pArea->w * s, pArea->h * s, 1, false);
      }
      return;
   }

   {
      SDL_GPUColorTargetInfo        target;
      SDL_GPUBufferBinding          vertices;
      SDL_GPUTextureSamplerBinding  samplers[5];
      SDL_GPURenderPass            *pPass;
      float                         rgUniform[4];

      SDL_zero(target);
      target.texture = pTarget->pHD;
      target.load_op = SDL_GPU_LOADOP_LOAD;
      target.store_op = SDL_GPU_STOREOP_STORE;

      vertices.buffer = gHD.pVertexBuffer;
      vertices.offset = gHD.uiVertexOffset;

      samplers[0].texture = gGPU.pAtlas;
      samplers[0].sampler = gGPU.pNearestSampler;
      samplers[1].texture = gHD.pAtlas;
      samplers[1].sampler = gGPU.pNearestSampler;
      samplers[2].texture = gHD.pScratch;
      samplers[2].sampler = gGPU.pNearestSampler;
      samplers[3].texture = gGPU.pPaletteTexture;
      samplers[3].sampler = gGPU.pNearestSampler;
      samplers[4].texture = gHD.pChunkTex;
      samplers[4].sampler = gGPU.pNearestSampler;

      rgUniform[0] = (float)(pTarget->pSurface->w * s);
      rgUniform[1] = (float)(pTarget->pSurface->h * s);
      rgUniform[2] = (float)s;
      rgUniform[3] = 0.0f;
      SDL_PushGPUVertexUniformData(pCommands, 0, rgUniform, sizeof(rgUniform));

      pPass = SDL_BeginGPURenderPass(pCommands, &target, 1, NULL);
      SDL_BindGPUGraphicsPipeline(pPass, gHD.pSpritePipeline);
      SDL_BindGPUVertexBuffers(pPass, 0, &vertices, 1);
      SDL_BindGPUFragmentSamplers(pPass, 0, samplers, 5);
      SDL_DrawGPUPrimitives(pPass, 4, gGPU.nInstances, 0, 0);
      SDL_EndGPURenderPass(pPass);

      gHD.uiVertexOffset += uiBytes;
   }
}

static VOID
VIDEO_GPU_HDCapture(
   SDL_GPUTexture *pTexture,
   Uint32          uiWidth,
   Uint32          uiHeight
)
/*++
  有截图请求时，把刚呈现的整帧读回来存成 BMP。
--*/
{
   SDL_GPUTransferBufferCreateInfo info;
   SDL_GPUTransferBuffer          *pBuffer;
   SDL_GPUTextureRegion            source;
   SDL_GPUTextureTransferInfo      destination;
   SDL_GPUCopyPass                *pCopyPass;
   const BYTE                     *pMapped;

   if (gHD.szCapture[0] == '\0')
   {
      return;
   }

   SDL_zero(info);
   info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
   info.size = uiWidth * uiHeight * 4;
   pBuffer = SDL_CreateGPUTransferBuffer(gGPU.pDevice, &info);
   if (pBuffer == NULL)
   {
      gHD.szCapture[0] = '\0';
      return;
   }

   SDL_zero(source);
   source.texture = pTexture;
   source.w = uiWidth;
   source.h = uiHeight;
   source.d = 1;
   SDL_zero(destination);
   destination.transfer_buffer = pBuffer;

   pCopyPass = SDL_BeginGPUCopyPass(VIDEO_GPU_Commands());
   SDL_DownloadFromGPUTexture(pCopyPass, &source, &destination);
   SDL_EndGPUCopyPass(pCopyPass);

   if (VIDEO_GPU_SubmitAndWait() &&
       (pMapped = (const BYTE *)SDL_MapGPUTransferBuffer(gGPU.pDevice, pBuffer, false)) != NULL)
   {
      SDL_Surface *pSurface = SDL_CreateSurfaceFrom(uiWidth, uiHeight, SDL_PIXELFORMAT_RGBA32,
         (void *)pMapped, uiWidth * 4);
      if (pSurface != NULL)
      {
         if (!SDL_SaveBMP(pSurface, gHD.szCapture))
         {
            UTIL_LogOutput(LOGLEVEL_ERROR, "[HD] capture %s failed: %s\n", gHD.szCapture, SDL_GetError());
         }
         SDL_DestroySurface(pSurface);
      }
      SDL_UnmapGPUTransferBuffer(gGPU.pDevice, pBuffer);
      UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] captured %ux%u -> %s (sprite hits %u, map tile hits %u, glyph hits %u, loads %u)\n",
         uiWidth, uiHeight, gHD.szCapture, gHD.dwHits, gHDMap.dwHits, gHDGlyph.dwHits, gHD.dwLoads);
   }
   SDL_ReleaseGPUTransferBuffer(gGPU.pDevice, pBuffer);
   gHD.szCapture[0] = '\0';
}

VOID
VIDEO_GPU_RequestCapture(
   const char *pszPath
)
{
   SDL_strlcpy(gHD.szCapture, pszPath, sizeof(gHD.szCapture));
}

static SDL_GPUShader *
VIDEO_GPU_HDShader(
   const unsigned char *pSPIRV,
   unsigned int         uiSPIRVLen,
   const unsigned char *pMSL,
   unsigned int         uiMSLLen,
   SDL_GPUShaderStage   stage,
   Uint32               uiSamplers,
   Uint32               uiUniformBuffers
)
/*++
  高清层着色器只编了 SPIR-V 和 MSL；只有 DXIL 的设备（Direct3D 12）上返回 NULL，高清层关闭。
--*/
{
   if (!(SDL_GetGPUShaderFormats(gGPU.pDevice) & (SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_MSL)))
   {
      return NULL;
   }
   return VIDEO_GPU_CreateShader(pSPIRV, uiSPIRVLen, pMSL, uiMSLLen, NULL, 0, stage, uiSamplers, uiUniformBuffers);
}

#define VIDEO_GPU_HD_SHADER(name, stage, samplers, uniforms) \
   VIDEO_GPU_HDShader(name##_spv, name##_spv_len, name##_msl, name##_msl_len, (stage), (samplers), (uniforms))

static VOID VIDEO_GPU_DrawFullscreen(SDL_GPUCommandBuffer *pCommands, SDL_GPUTexture *pTarget,
   const SDL_Rect *pViewport, BOOL fClear, SDL_GPUGraphicsPipeline *pPipeline, SDL_GPUTexture *pImage,
   SDL_GPUSampler *pSampler);

static BOOL
VIDEO_GPU_HDDrawCRT(
   SDL_GPUCommandBuffer *pCommands,
   SDL_GPUTexture       *pSwapchain,
   const SDL_Rect       *pViewport,
   SDL_GPUTexture       *pImage,
   Uint32                uiImageWidth,
   Uint32                uiImageHeight
)
/*++
  复古 CRT 滤镜开着就用它把整帧画到窗口，返回 TRUE；没开或管线建不出来返回 FALSE（照常画）。
--*/
{
   float rgSize[8];
   if (!gHD.fCRT || gGPU.pWindow == NULL) return FALSE;
   if (gHD.pCRTPipeline == NULL)
   {
      gHD.pCRTPipeline = VIDEO_GPU_CreatePipeline(VIDEO_GPU_HD_SHADER(crt_hd_frag, SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1),
         SDL_GetGPUSwapchainTextureFormat(gGPU.pDevice, gGPU.pWindow), FALSE);
      if (gHD.pCRTPipeline == NULL) { gHD.fCRT = FALSE; return FALSE; }
   }
   rgSize[0] = (float)uiImageWidth; rgSize[1] = (float)uiImageHeight;
   rgSize[2] = (float)pViewport->w; rgSize[3] = (float)pViewport->h;
   rgSize[4] = (float)SCREEN_WIDTH; rgSize[5] = (float)SCREEN_HEIGHT; rgSize[6] = rgSize[7] = 0.0f;
   SDL_PushGPUFragmentUniformData(pCommands, 0, rgSize, sizeof(rgSize));
   VIDEO_GPU_DrawFullscreen(pCommands, pSwapchain, pViewport, TRUE, gHD.pCRTPipeline, pImage, gGPU.pLinearSampler);
   return TRUE;
}

BOOL
VIDEO_HD_CRT(
   VOID
)
{
   return gHD.fCRT;
}

VOID
VIDEO_HD_SetCRT(
   BOOL fOn
)
/*++
  局内开关复古 CRT 滤镜（C 键、系统菜单「复古滤镜」）。高清和原版画面都能套。
--*/
{
   gHD.fCRT = fOn;
   UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] CRT filter: %s\n", fOn ? "on" : "off");
   VIDEO_HD_SaveSettings();
}

INT
VIDEO_HD_FX(
   VOID
)
{
   return gHD.iScale ? gHD.iFX : 0;
}

VOID
VIDEO_HD_SetFX(
   INT iLevel
)
/*++
  特效强度：0 关（不震屏、不顿帧）、1 标准、2 强。只管高清画面；原版画面照原版。
--*/
{
   gHD.iFX = SDL_clamp(iLevel, 0, 2);
   UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] FX level: %d\n", gHD.iFX);
   VIDEO_HD_SaveSettings();
}

VOID
VIDEO_HD_Shake(
   float fStrength
)
/*++
  给震屏加能量（0..1）。能量随时间线性衰减，偏移 = 能量 × 最大幅度 × 平滑噪声，方向每帧随机变化：
  大招开头猛、尾巴自然收住，不像原版那样整屏上下齐跳。
--*/
{
   if (!VIDEO_HD_Shown() || gHD.iFX == 0) return;
   if (gHD.iFX == 2) fStrength *= 1.3f;
   if (fStrength > 1.0f) fStrength = 1.0f;
   if (gHD.fTrauma < fStrength) gHD.fTrauma = fStrength;
}

VOID
VIDEO_HD_Impact(
   float fStrength,
   INT   iHitStopMS
)
/*++
  命中瞬间：震一下，并把刚画出的命中帧定住一小会儿（顿帧），让打击有分量。
  调用前这一帧必须已经 VIDEO_UpdateScreen 过。
--*/
{
   if (!VIDEO_HD_Shown() || gHD.iFX == 0) return;
   VIDEO_HD_Shake(fStrength);
   SDL_Delay(gHD.iFX == 2 ? iHitStopMS * 3 / 2 : iHitStopMS);
   gHD.qwShakeTick = SDL_GetTicks();   // 定帧那段不算衰减，松开后才开始晃
}

static VOID
VIDEO_HD_ShakeOffset(
   float *pfX,
   float *pfY
)
{
   Uint64 now = SDL_GetTicks();
   float  dt = (gHD.qwShakeTick == 0) ? 0.0f : (float)(now - gHD.qwShakeTick) / 1000.0f;
   float  t = (float)now / 1000.0f, amp;

   gHD.qwShakeTick = now;
   if (dt > 0.1f) dt = 0.1f;
   gHD.fTrauma -= dt * 1.5f;          // 满能量约 0.65 秒衰减完
   if (gHD.fTrauma < 0.0f) gHD.fTrauma = 0.0f;
   if (!VIDEO_HD_Shown() || gHD.iFX == 0) gHD.fTrauma = 0.0f;
   amp = gHD.fTrauma * (gHD.iFX == 2 ? 8.0f : 6.0f) * gHD.iScale;   // 原版像素：普攻命中约 2.5（强 4），大招约 5（强 8）
   *pfX = amp * (0.6f * SDL_sinf(t * 47.0f) + 0.4f * SDL_sinf(t * 83.0f + 1.7f));
   *pfY = amp * 0.75f * (0.6f * SDL_sinf(t * 53.0f + 0.9f) + 0.4f * SDL_sinf(t * 97.0f + 2.3f));
   gHD.fShaken = (amp > 0.0f);
}

typedef struct tagHDSKILLFX
{
   float dim, zoom, lines, flash, shake, tint, r, g, b;
   int   hitstop;
   BOOL  fSet;
} HDSKILLFX;

static HDSKILLFX gHDSkill[256];
static BOOL      gHDSkillLoaded = FALSE;

static VOID
VIDEO_HD_LoadSkillFX(
   VOID
)
/*++
  读 <美术包>/fx/skills.txt：每行「magic <法术号> 键=值 ...」，# 后是注释。
  键：dim 压暗 0..1、zoom 推镜比例（0.05 = 放大 5%）、lines 速度线 0..1、flash 命中闪白 0..1、
  shake 命中震屏 0..1、tint 元素调色强度 0..1、color=r,g,b（0..1）、hitstop 命中顿帧毫秒。
  没写的法术没有额外动效（原版效果照常）。
--*/
{
   FILE *fp;
   char  szLine[512];

   gHDSkillLoaded = TRUE;
   SDL_zero(gHDSkill);
   if (gHD.szArt[0] == '\0') return;
   fp = fopen(PAL_va(0, "%s/fx/skills.txt", gHD.szArt), "r");
   if (fp == NULL) return;
   while (fgets(szLine, sizeof(szLine), fp) != NULL)
   {
      char      *p = SDL_strchr(szLine, '#'), *tok, *save = NULL;
      int        n = -1;
      HDSKILLFX  fx;

      if (p) *p = '\0';
      if (SDL_sscanf(szLine, "magic %d", &n) != 1 || n < 0 || n >= 256) continue;
      SDL_zero(fx);
      fx.r = fx.g = fx.b = 1.0f;
      for (tok = SDL_strtok_r(szLine, " \t\r\n", &save); tok; tok = SDL_strtok_r(NULL, " \t\r\n", &save))
      {
         float v = 0;
         if (SDL_sscanf(tok, "dim=%f", &v) == 1) fx.dim = v;
         else if (SDL_sscanf(tok, "zoom=%f", &v) == 1) fx.zoom = v;
         else if (SDL_sscanf(tok, "lines=%f", &v) == 1) fx.lines = v;
         else if (SDL_sscanf(tok, "flash=%f", &v) == 1) fx.flash = v;
         else if (SDL_sscanf(tok, "shake=%f", &v) == 1) fx.shake = v;
         else if (SDL_sscanf(tok, "tint=%f", &v) == 1) fx.tint = v;
         else if (SDL_sscanf(tok, "hitstop=%f", &v) == 1) fx.hitstop = (int)v;
         else if (SDL_strncmp(tok, "color=", 6) == 0) SDL_sscanf(tok + 6, "%f,%f,%f", &fx.r, &fx.g, &fx.b);
      }
      fx.fSet = TRUE;
      gHDSkill[n] = fx;
   }
   fclose(fp);
}

static const HDSKILLFX *
VIDEO_HD_SkillOf(
   int iMagic
)
{
   if (!VIDEO_HD_Shown() || gHD.iFX == 0 || iMagic < 0 || iMagic >= 256) return NULL;
   if (!gHDSkillLoaded) VIDEO_HD_LoadSkillFX();
   return gHDSkill[iMagic].fSet ? &gHDSkill[iMagic] : NULL;
}

VOID
VIDEO_HD_SkillCharge(
   int iMagic,
   int iX,
   int iY
)
/*++
  施法蓄力（我方施法前的动作）：画面压暗、镜头往施法者推近、速度线。只有配了 zoom/lines 的大招才有。
  坐标是原版 320x200 坐标。
--*/
{
   const HDSKILLFX *fx = VIDEO_HD_SkillOf(iMagic);
   float            k = (gHD.iFX == 2) ? 1.3f : 1.0f;

   if (fx == NULL || (fx->zoom <= 0.0f && fx->lines <= 0.0f)) return;
   gHD.iSkill = iMagic;
   gHD.fxCX = (float)((iX + g_iSafeX) * gHD.iScale);   // 战斗坐标是安全区坐标
   gHD.fxCY = (float)((iY + g_iSafeY) * gHD.iScale);
   gHD.fxDimTo = fx->dim;
   gHD.fxZoomTo = fx->zoom * k;
   gHD.fxLinesTo = fx->lines;
}

VOID
VIDEO_HD_SkillStart(
   int iMagic,
   int iX,
   int iY
)
/*++
  法术特效开始放：压暗、元素调色，镜头中心移到目标处（推镜收回一半，给特效留出画面）。
--*/
{
   const HDSKILLFX *fx = VIDEO_HD_SkillOf(iMagic);

   if (fx == NULL) return;
   gHD.iSkill = iMagic;
   gHD.fxCX = (float)((iX + g_iSafeX) * gHD.iScale);   // 战斗坐标是安全区坐标
   gHD.fxCY = (float)((iY + g_iSafeY) * gHD.iScale);
   gHD.fxDimTo = fx->dim;
   gHD.fxZoomTo = fx->zoom * 0.5f * ((gHD.iFX == 2) ? 1.3f : 1.0f);
   gHD.fxLinesTo = 0.0f;
   gHD.fxTintTo = fx->tint;
   gHD.fxTintRGB[0] = fx->r;
   gHD.fxTintRGB[1] = fx->g;
   gHD.fxTintRGB[2] = fx->b;
}

VOID
VIDEO_HD_SkillImpact(
   int iMagic
)
/*++
  法术打中的一刻：闪白、震屏、推镜一下，大招再顿一下。
--*/
{
   const HDSKILLFX *fx = VIDEO_HD_SkillOf(iMagic);

   if (fx == NULL) return;
   gHD.fxFlash = SDL_min(1.0f, fx->flash * ((gHD.iFX == 2) ? 1.2f : 1.0f));
   gHD.fxPunch = fx->zoom > 0.0f ? 0.03f : 0.0f;
   if (fx->shake > 0.0f) VIDEO_HD_Shake(fx->shake);
   if (fx->hitstop > 0)
   {
      VIDEO_UpdateScreen(NULL);
      SDL_Delay(gHD.iFX == 2 ? fx->hitstop * 3 / 2 : fx->hitstop);
      gHD.qwShakeTick = SDL_GetTicks();
   }
}

VOID
VIDEO_HD_SkillEnd(
   VOID
)
/*++
  法术放完：压暗、调色、推镜平滑退回。
--*/
{
   gHD.iSkill = -1;
   gHD.fxDimTo = gHD.fxZoomTo = gHD.fxLinesTo = gHD.fxTintTo = 0.0f;
}

static VOID
VIDEO_HD_FXFrame(
   HDPRESENTPARAMS *p
)
/*++
  每次出帧：算震屏偏移，技能动效各量向目标平滑逼近（约 0.15 秒到位），闪白、推镜衰减。
--*/
{
   Uint64 now = SDL_GetTicks();
   float  dt, a;

   dt = (gHD.qwShakeTick == 0) ? 0.0f : (float)(now - gHD.qwShakeTick) / 1000.0f;
   if (dt > 0.1f) dt = 0.1f;
   VIDEO_HD_ShakeOffset(&p->fx[0], &p->fx[1]);
   if (!VIDEO_HD_Shown() || gHD.iFX == 0)
   {
      gHD.fxDim = gHD.fxZoom = gHD.fxLines = gHD.fxTint = gHD.fxFlash = gHD.fxPunch = 0.0f;
      gHD.fxDimTo = gHD.fxZoomTo = gHD.fxLinesTo = gHD.fxTintTo = 0.0f;
   }
   a = 1.0f - SDL_expf(-dt * 14.0f);
   gHD.fxDim += (gHD.fxDimTo - gHD.fxDim) * a;
   gHD.fxZoom += (gHD.fxZoomTo - gHD.fxZoom) * a;
   gHD.fxLines += (gHD.fxLinesTo - gHD.fxLines) * a;
   gHD.fxTint += (gHD.fxTintTo - gHD.fxTint) * a;
   gHD.fxFlash = SDL_max(0.0f, gHD.fxFlash - dt * 3.0f);   // 闪白约 0.2–0.3 秒退掉
   gHD.fxPunch = SDL_max(0.0f, gHD.fxPunch - dt * 0.15f);
   if (gHD.fxDim < 0.002f && gHD.fxDimTo == 0.0f) gHD.fxDim = 0.0f;
   if (gHD.fxZoom < 0.0005f && gHD.fxZoomTo == 0.0f) gHD.fxZoom = 0.0f;
   if (gHD.fxLines < 0.002f && gHD.fxLinesTo == 0.0f) gHD.fxLines = 0.0f;
   if (gHD.fxTint < 0.002f && gHD.fxTintTo == 0.0f) gHD.fxTint = 0.0f;
   p->fx2[0] = gHD.fxDim;
   p->fx2[1] = gHD.fxFlash;
   p->fx2[2] = gHD.fxLines;
   p->fx2[3] = gHD.fxZoom + gHD.fxPunch;
   p->fx3[0] = gHD.fxCX;
   p->fx3[1] = gHD.fxCY;
   p->fx3[2] = (float)(now % 100000) / 1000.0f;
   p->fxTint[0] = gHD.fxTintRGB[0];
   p->fxTint[1] = gHD.fxTintRGB[1];
   p->fxTint[2] = gHD.fxTintRGB[2];
   p->fxTint[3] = gHD.fxTint;
}

BOOL
VIDEO_HD_ShakeActive(
   VOID
)
/*++
  震屏还没停稳：游戏这时若停着不重画（等按键、过场停顿），要由事件循环替它出帧，否则画面会定格在歪的位置。
--*/
{
   return gHD.fTrauma > 0.0f || gHD.fShaken || gHD.fxDim > 0.0f || gHD.fxZoom > 0.0f || gHD.fxLines > 0.0f ||
      gHD.fxTint > 0.0f || gHD.fxFlash > 0.0f || gHD.fxPunch > 0.0f;
}

static SDL_GPUGraphicsPipeline *
VIDEO_GPU_HDCreateSpritePipeline(
   VOID
)
{
   SDL_GPUGraphicsPipelineCreateInfo info;
   SDL_GPUColorTargetDescription     target;
   SDL_GPUVertexBufferDescription    buffer;
   SDL_GPUVertexAttribute            attributes[7];
   SDL_GPUGraphicsPipeline          *pPipeline = NULL;
   SDL_GPUShader *pVertexShader = VIDEO_GPU_HD_SHADER(sprite_hd_vert, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
   SDL_GPUShader *pFragmentShader = VIDEO_GPU_HD_SHADER(sprite_hd_frag, SDL_GPU_SHADERSTAGE_FRAGMENT, 5, 0);

   if (pVertexShader != NULL && pFragmentShader != NULL)
   {
      SDL_zero(buffer);
      buffer.slot = 0;
      buffer.pitch = sizeof(GPUHDINSTANCE);
      buffer.input_rate = SDL_GPU_VERTEXINPUTRATE_INSTANCE;

      SDL_zero(attributes);
      attributes[0].location = 0;
      attributes[0].format = SDL_GPU_VERTEXELEMENTFORMAT_SHORT2;
      attributes[0].offset = offsetof(GPUHDINSTANCE, dstX);
      attributes[1].location = 1;
      attributes[1].format = SDL_GPU_VERTEXELEMENTFORMAT_USHORT2;
      attributes[1].offset = offsetof(GPUHDINSTANCE, w);
      attributes[2].location = 2;
      attributes[2].format = SDL_GPU_VERTEXELEMENTFORMAT_USHORT2;
      attributes[2].offset = offsetof(GPUHDINSTANCE, srcX);
      attributes[3].location = 3;
      attributes[3].format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4;
      attributes[3].offset = offsetof(GPUHDINSTANCE, mode);
      attributes[4].location = 4;
      attributes[4].format = SDL_GPU_VERTEXELEMENTFORMAT_USHORT2;
      attributes[4].offset = offsetof(GPUHDINSTANCE, hdX);
      attributes[5].location = 5;
      attributes[5].format = SDL_GPU_VERTEXELEMENTFORMAT_USHORT2;
      attributes[5].offset = offsetof(GPUHDINSTANCE, padX);
      attributes[6].location = 6;
      attributes[6].format = SDL_GPU_VERTEXELEMENTFORMAT_USHORT2;
      attributes[6].offset = offsetof(GPUHDINSTANCE, fillX);

      SDL_zero(target);
      target.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;

      SDL_zero(info);
      info.rasterizer_state.enable_depth_clip = true;   // 同 video_gpu.c：设备不要求 depth clamp
      info.vertex_shader = pVertexShader;
      info.fragment_shader = pFragmentShader;
      info.vertex_input_state.vertex_buffer_descriptions = &buffer;
      info.vertex_input_state.num_vertex_buffers = 1;
      info.vertex_input_state.vertex_attributes = attributes;
      info.vertex_input_state.num_vertex_attributes = 7;
      info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP;
      info.target_info.color_target_descriptions = &target;
      info.target_info.num_color_targets = 1;
      pPipeline = SDL_CreateGPUGraphicsPipeline(gGPU.pDevice, &info);
   }
   SDL_ReleaseGPUShader(gGPU.pDevice, pVertexShader);
   SDL_ReleaseGPUShader(gGPU.pDevice, pFragmentShader);
   return pPipeline;
}

static VOID
VIDEO_GPU_HDInit(
   VOID
)
/*++
  按环境变量打开高清层。任何一步失败就关掉它，游戏照常用原版画面。
--*/
{
   const char             *s;
   int                     w, h;
   SDL_GPUBufferCreateInfo buffer;

   s = SDL_getenv("SDLPAL_HD_SCALE");
   gHD.iScale = (s != NULL) ? SDL_clamp(SDL_atoi(s), 0, HD_MAX_SCALE) : 0;
   if (s == NULL && SDL_getenv("SDLPAL_HD_ART") == NULL && VIDEO_HD_FindDefaultArt(gHD.szArt, sizeof(gHD.szArt)))
   {
      //
      // 手机 / 平板设不了环境变量：游戏数据旁边（iOS 是 Documents/hd2d）或 App 包里有 hd2d 美术包，就自动 4 倍高清 + 现代界面
      //
      gHD.iScale = 4;
      gHD.fAutoPack = TRUE;
   }
   if (gHD.iScale < 2)
   {
      gHD.iScale = 0;
      return;
   }
   s = SDL_getenv("SDLPAL_HD_TINT");
   gHD.fTint = (s != NULL && s[0] != '\0' && s[0] != '0');
   gHD.iFX = 1;
   gHD.iSkill = -1;
   VIDEO_HD_LoadSettings();
   gHD.fNoSave = (SDL_getenv("SDLPAL_AUTO_KEYS") != NULL || SDL_getenv("SDLPAL_AUTO_SLOT") != NULL) &&
      SDL_getenv("SDLPAL_TEST_SAVE_SETTINGS") == NULL;   // 自动测试默认不写；测存取本身时用这个变量放行
   s = SDL_getenv("SDLPAL_CRT");
   if (s != NULL) gHD.fCRT = (s[0] != '\0' && s[0] != '0');
   s = SDL_getenv("SDLPAL_HD_VIEW");
   if (s != NULL) gHD.fHidden = (s[0] == '0');
   s = SDL_getenv("SDLPAL_FX");
   if (s != NULL) gHD.iFX = SDL_clamp(SDL_atoi(s), 0, 2);
   s = SDL_getenv("SDLPAL_HD_ART");
   if (!gHD.fAutoPack) SDL_strlcpy(gHD.szArt, (s != NULL) ? s : "", sizeof(gHD.szArt));
   s = SDL_getenv("SDLPAL_HD_DUMP");
   SDL_strlcpy(gHD.szDump, (s != NULL) ? s : "", sizeof(gHD.szDump));

   w = SCREEN_WIDTH * gHD.iScale;
   h = SCREEN_HEIGHT * gHD.iScale;

   gHD.pSpritePipeline = VIDEO_GPU_HDCreateSpritePipeline();
   gHD.pEffectPipeline = VIDEO_GPU_CreatePipeline(
      VIDEO_GPU_HD_SHADER(effect_hd_frag, SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1), SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, FALSE);
   gHD.pPresentPipeline = VIDEO_GPU_CreatePipeline(
      VIDEO_GPU_HD_SHADER(present_hd_frag, SDL_GPU_SHADERSTAGE_FRAGMENT, 6, 1), SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, FALSE);
   gHD.pAtlas = VIDEO_GPU_CreateTexture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER,
      HD_ATLAS_SIZE, HD_ATLAS_SIZE);
   gHD.pChunkTex = VIDEO_GPU_CreateTexture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER,
      HD_CHUNK_SLOTS_X * HD_CHUNK, HD_CHUNK_SLOTS_Y * HD_CHUNK);
   gHD.pScratch = VIDEO_GPU_CreateTexture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER, w, h);
   gHD.pIndex = VIDEO_GPU_CreateTexture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
      SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, w, h);
   gHD.pScreen = VIDEO_GPU_CreateTexture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
      SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, w, h);
   gHD.pGBuf = VIDEO_GPU_CreateTexture(SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER, w, h);
   s = SDL_getenv("SDLPAL_HD_LIGHT");
   gHD.fNight = (s != NULL && SDL_strcasecmp(s, "night") == 0);
   SDL_zero(buffer);
   buffer.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
   buffer.size = VERTEX_RING;
   gHD.pVertexBuffer = SDL_CreateGPUBuffer(gGPU.pDevice, &buffer);
   gHD.pInstances = (GPUHDINSTANCE *)SDL_malloc(MAX_INSTANCES * sizeof(GPUHDINSTANCE));
   gHD.pEntries = (HDENTRY *)SDL_calloc(HD_SLOTS, sizeof(HDENTRY));
   gHD.dwEpoch = 1;

   if (gHD.pSpritePipeline == NULL || gHD.pEffectPipeline == NULL || gHD.pPresentPipeline == NULL ||
       gHD.pAtlas == NULL || gHD.pChunkTex == NULL || gHD.pScratch == NULL || gHD.pIndex == NULL || gHD.pScreen == NULL || gHD.pGBuf == NULL ||
       gHD.pVertexBuffer == NULL || gHD.pInstances == NULL || gHD.pEntries == NULL)
   {
      UTIL_LogOutput(LOGLEVEL_ERROR, "[HD] resources could not be created (%s); HD layer off\n", SDL_GetError());
      gHD.iScale = 0;
      return;
   }

   if (gHD.szArt[0] != '\0')
   {
      VIDEO_GPU_HDScanArt();
      VIDEO_GPU_HDLoadGlyphs();
      VIDEO_HDUI_Init();
   }
   else
   {
      UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] scale %d, no art pack (SDLPAL_HD_ART)\n", gHD.iScale);
   }

   if (gHD.szDump[0] != '\0')
   {
      gHD.pDumped = (Uint64 *)SDL_calloc(HD_SLOTS * 4, sizeof(Uint64));
      gHD.fpDumpIndex = fopen(PAL_va(0, "%s/index.tsv", gHD.szDump), "a");
      UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] dumping originals to %s\n", gHD.szDump);
   }
}

BOOL
VIDEO_HD_CapturePending(
   VOID
)
/*++
  有截图请求还没落盘（画面停着不重画时，比如状态页等按键）：让空闲出帧再出一帧把它存下来。
--*/
{
   return gHD.szCapture[0] != '\0';
}

VOID
VIDEO_HD_SetAmbient(
   BOOL fOn
)
/*++
  过场动画满屏：画布比 320x200 大时（宽屏 / 胖屏），安全区外不再是黑边，而是当前这帧放大、模糊、压暗铺满，
  跟着画面每帧变（类似视频网站的氛围铺底）。由 PAL_RNGPlay 开关。
--*/
{
   gHD.fAmbient = fOn;
}

VOID
VIDEO_HD_CaptureSurface(
   SDL_Surface *pSurface
)
/*++
  AVI 等直接上屏的帧不经过高清合成，自动截图要直接存这一帧（存的是拼好铺底后、真正上屏的那张）。
--*/
{
   if (gHD.szCapture[0] == '\0' || pSurface == NULL) return;
   if (!SDL_SaveBMP(pSurface, gHD.szCapture))
   {
      UTIL_LogOutput(LOGLEVEL_ERROR, "[HD] capture %s failed: %s\n", gHD.szCapture, SDL_GetError());
   }
   else
   {
      UTIL_LogOutput(LOGLEVEL_WARNING, "[HD] captured video frame %dx%d -> %s\n", pSurface->w, pSurface->h, gHD.szCapture);
   }
   gHD.szCapture[0] = '\0';
}

