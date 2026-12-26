// FE4 widescreen: decides, line by line, what the area beyond the original 256 pixels shows,
// using only data the game already has:
//  - map screen: the map's own tile layout and tile definitions in RAM, drawn with the tiles and
//    palettes the game has loaded into video memory;
//  - battle screen: the battle background, whose art in video memory is wider than the screen;
//  - everything else: black sides (the original 4:3 picture is left untouched).
#include <string.h>
#include "fe4wide.h"
#include "ppu.h"

// RAM locations (bank $7E/$7F offsets into snes->ram)
#define MAP_TILEDEFS  0x10000  // $7F:0000: 8 bytes per 16x16 map tile: TL, BL, TR, BR tilemap words
#define MAP_GRID      0x12400  // $7F:2400: 16-bit map tile numbers, 64 per row
#define MAP_GRID_ROW  0x80
#define MAP_MASK      0x0596   // $7E:0596: the metatile mask the game's draw code ANDs each cell with ($3FF);
                               // the bits above it are area flags (chapters 2-5 and 7-11 use them)
#define CAM_LIMITS    0x0740   // $7E:0740: camera min x, max x, min y, max y (pixels)
#define RANGE_GRID    0x179EE  // $7E:79EE + y*64 + x: 0 = none, $80 = attack border, else reachable

int fe4wide_selftest; // redraw the whole 256-wide picture through the extension path (testing)

static uint16_t rd16(const Snes* s, uint32_t a) { return s->ram[a] | (s->ram[a + 1] << 8); }

// the area the game lets the camera show: [x0, x1) x [y0, y1)
typedef struct { int x0, x1, y0, y1; } Bounds;
static int map_bounds(const Snes* s, Bounds* b) {
  int minx = rd16(s, CAM_LIMITS), maxx = rd16(s, CAM_LIMITS + 2), miny = rd16(s, CAM_LIMITS + 4), maxy = rd16(s, CAM_LIMITS + 6);
  b->x0 = minx; b->x1 = maxx + 256; b->y0 = miny; b->y1 = maxy + 224;
  return minx <= maxx && miny <= maxy && b->x1 <= 1024 && b->y1 <= 1024;
}


static int is_map_line(const Ppu* p) {
  const BgLayer* b = &p->bgLayer[0];
  return p->mode == 1 && b->tilemapAdr == 0x5000 && b->tileAdr == 0x0000 && !b->tilemapWider && !b->tilemapHigher &&
    p->layer[0].mainScreenEnabled;
}

static int is_battle_bg_line(const Ppu* p) {
  const BgLayer* b = &p->bgLayer[1];
  return p->mode == 1 && b->tilemapAdr == 0x6000 && b->tilemapWider && p->layer[1].mainScreenEnabled;
}

static uint16_t map_tile(Ppu* p, int layer, int px, int py, bool* opaque, void* ctx);

// Once per frame: does what the game shows in its 256-wide view match what the RAM data predicts?
// Only layers that match are extended, so a screen that reuses these layers for something else
// never gets wrong tiles in the extra area.
typedef struct {
  Snes* s;
  uint32_t frame;
  int checked, mapOk, rangeOk, rangeH, rangeV;
  int lastLine, mapLines, otherWide, leftMargin, rightMargin;
  // Battle foreground column occupancy (derived only from current VRAM).
  unsigned char fgColumns[1024];
  int fgReady, fgWidth, fgHeight, fgMap, fgTiles, fgBig;
  int fgScroll, fgLeft, fgRight, fgBattle;
} Ctx;
static Ctx ctxs[4]; static int nctx;

static int range_layer(const Ppu* p) {
  const BgLayer* b1 = &p->bgLayer[0]; const BgLayer* b3 = &p->bgLayer[2];
  return b3->tilemapAdr == 0x5800 && !b3->tilemapWider && !b3->tilemapHigher && !b3->bigTiles &&
    b3->hScroll == b1->hScroll && b3->vScroll == b1->vScroll &&
    (p->layer[2].mainScreenEnabled || (p->layer[2].subScreenEnabled && p->addSubscreen));
}
static void validate(Ppu* p, Ctx* c) {
  int bad1 = 0, n = 0;
  const BgLayer* b1 = &p->bgLayer[0]; const BgLayer* b3 = &p->bgLayer[2];
  for(int sy = 16; sy < 208; sy += 16) for(int sx = 16; sx < 240; sx += 16) {
    int wx = sx + b1->hScroll, wy = sy + 1 + b1->vScroll;
    uint16_t ring = p->vram[(0x5000 + ((wy >> 3) & 31) * 32 + ((wx >> 3) & 31)) & 0x7fff];
    bool op; uint16_t pred = map_tile(p, 0, wx, wy, &op, c->s);
    n++;
    if(!op || pred != ring) bad1++;
  }
  c->mapOk = bad1 <= n / 20;   // allow a few tiles mid-update (map events)
  c->rangeOk = 0;
  c->rangeH = b3->hScroll; c->rangeV = b3->vScroll;
  if(!range_layer(p)) return;
  // An empty native viewport is NOT proof that the range RAM is active.
  // Sample every native 8x8 tile apart from the streaming seams, and require
  // positive native evidence before drawing any RAM-derived overlay outside it.
  int matching = 0, bad3 = 0;
  for(int sy = 0; sy < 224; sy += 8) for(int sx = 8; sx < 248; sx += 8) {
    int ux = sx + b3->hScroll, uy = sy + 1 + b3->vScroll;
    uint16_t r3 = p->vram[(b3->tilemapAdr + ((uy >> 3) & 31) * 32 + ((ux >> 3) & 31)) & 0x7fff];
    bool op; uint16_t p3 = map_tile(p, 2, ux, uy, &op, c->s);
    if(op && p3 == r3) matching++;
    else if(op || r3 != 0x00FF) bad3++;
  }
  c->rangeOk = matching > bad3 && bad3 <= 4;
}

static int clamp_margin(int n) {
  return n < 0 ? 0 : n > FE4WIDE_EXT ? FE4WIDE_EXT : n;
}

// Pixel column occupancy of a 4bpp Mode-1 tile. A nonzero palette index
// is foreground; zero is transparent. Include flipped tiles and 16x16 maps.
static unsigned fg_tile_columns(const Ppu* p, int tileAdr, unsigned tile) {
  unsigned bits = 0;
  int base = tileAdr + (tile & 0x3ff) * 16;
  for(int y=0; y<8; y++) {
    unsigned planes = p->vram[(base+y)&0x7fff] | p->vram[(base+y+8)&0x7fff];
    bits |= planes | (planes >> 8);
  }
  return bits & 255;
}

static void fg_build_columns(Ppu* p, Ctx* c) {
  const BgLayer* b = &p->bgLayer[0];
  int cols = b->tilemapWider ? 64 : 32, rows = b->tilemapHigher ? 64 : 32;
  int step = b->bigTiles ? 16 : 8;
  c->fgWidth = cols * step; c->fgHeight = rows * step;
  c->fgMap = b->tilemapAdr; c->fgTiles = b->tileAdr; c->fgBig = b->bigTiles;
  memset(c->fgColumns, 0, sizeof c->fgColumns);
  unsigned char masks[1024] = {0}, visited[1024] = {0};
  for(int y=0; y<rows; y++) for(int x=0; x<cols; x++) {
    int adr = b->tilemapAdr + (y&31)*32 + (x&31) +
                (x>>5)*0x400 + (y>>5)*(b->tilemapWider?0x800:0x400);
    unsigned word = p->vram[adr&0x7fff];
    int halves = b->bigTiles ? 2 : 1;
    for(int tx=0; tx<halves; tx++) for(int ty=0; ty<halves; ty++) {
      unsigned tile = ((word&1023) + (tx ^ (halves==2 && !!(word&0x4000))) +
                         16*(ty ^ (halves==2 && !!(word&0x8000)))) & 1023;
      if(!visited[tile]) {
        masks[tile] = fg_tile_columns(p,b->tileAdr,tile);
        visited[tile] = 1;
      }
      for(int px=0; px<8; px++) {
        int bit = word&0x4000 ? px : 7-px;
        if(masks[tile]&(1u<<bit)) c->fgColumns[x*step+tx*8+px]=1;
      }
    }
  }
  c->fgReady = 1;
}

static void fg_bounds(Ppu* p, Ctx* c) {
  const BgLayer* b = &p->bgLayer[0];
  int width = (b->tilemapWider ? 64 : 32) * (b->bigTiles ? 16 : 8);
  int height = (b->tilemapHigher ? 64 : 32) * (b->bigTiles ? 16 : 8);
  if(!c->fgReady || c->fgWidth!=width || c->fgHeight!=height ||
     c->fgMap!=b->tilemapAdr || c->fgTiles!=b->tileAdr || c->fgBig!=b->bigTiles) {
    fg_build_columns(p,c);
    c->fgScroll=-1;
  }
  int h=b->hScroll;
  if(c->fgScroll == h) return;
  c->fgScroll=h;
  c->fgLeft=c->fgRight=0;
  int wm=width-1;
  // Only finish a foreground silhouette intersecting a native edge.
  // Stop at the first wholly transparent column, before a new object.
  // The same rule works across tilemap wrap: a complete unrelated
  // instance is never added merely because the tilemap repeats.
  if(c->fgColumns[h&wm])
    while(c->fgLeft<FE4WIDE_EXT && c->fgColumns[(h-1-c->fgLeft)&wm]) c->fgLeft++;
  if(c->fgColumns[(h+255)&wm])
    while(c->fgRight<FE4WIDE_EXT && c->fgColumns[(h+256+c->fgRight)&wm]) c->fgRight++;
  // A 256px periodic map has the SAME seam on both edges. If an object
  // crosses it, finish only the side needing the smaller continuation;
  // avoid fabricating two complete copies of that same object.
  if(width==256 && c->fgLeft && c->fgRight) {
    if(c->fgLeft<=c->fgRight) c->fgRight=0;
    else c->fgLeft=0;
  }
}

// Fetch an existing native BG1 tile only in the permitted screen strip.
static uint16_t fg_tile(Ppu* p, Ctx* c, int px, int py, bool* opaque) {
  const BgLayer* b=&p->bgLayer[0];
  int x=px-b->hScroll;
  *opaque = x>=-c->fgLeft && x<256+c->fgRight;
  if(!*opaque) return 0;
  px &= 0x3ff; py &= 0x3ff;
  int shift=b->bigTiles?4:3, bit=b->bigTiles?0x200:0x100;
  int adr=b->tilemapAdr + ((py>>shift)&31)*32 + ((px>>shift)&31);
  if((px&bit)&&b->tilemapWider) adr+=0x400;
  if((py&bit)&&b->tilemapHigher) adr+=b->tilemapWider?0x800:0x400;
  return p->vram[adr&0x7fff];
}

static void policy(Ppu* p, int line, PpuWideLine* out, void* ctx) {
  Ctx* c = (Ctx*)ctx;
  Snes* s = c->s;
  if(line == 1 || c->frame != s->frames) {
    c->frame = s->frames;
    c->checked = c->mapOk = c->rangeOk = 0;
    c->lastLine = c->mapLines = c->otherWide = 0;
    c->leftMargin = c->rightMargin = FE4WIDE_EXT;
    c->fgReady = c->fgBattle = 0;
    c->fgScroll = -1;
  }
  c->fgBattle = 0;
  // Track geometry of the same rendered frame, not the controller/assist state.
  // Out-of-map columns must be outside the world on EVERY rendered map line.
  if(line <= 224) c->lastLine = line;
  Bounds bd;
  int map = !p->forcedBlank && is_map_line(p) && map_bounds(s, &bd);
  if(map && !c->checked) { validate(p, c); c->checked = 1; }
  if(map && c->mapOk) {
    if(line <= 224) {
      int h = p->bgLayer[0].hScroll;
      int l = clamp_margin(FE4WIDE_EXT + bd.x0 - h);
      int r = clamp_margin(FE4WIDE_EXT + h + 256 - bd.x1);
      if(l < c->leftMargin) c->leftMargin = l;
      if(r < c->rightMargin) c->rightMargin = r;
      c->mapLines++;
    }
    out->enabled = true;
    out->innerFix = fe4wide_selftest ? 128 : 8; // the game masks 8 columns at each edge to hide tile streaming
    out->layerMode[0] = PPU_WIDE_VIRTUAL;
    out->layerMode[1] = PPU_WIDE_HIDE;
    // Disable extrapolation when the layer changes configuration mid-frame.
    const BgLayer* b3 = &p->bgLayer[2];
    out->layerMode[2] = (range_layer(p) && c->rangeOk &&
                        b3->hScroll == c->rangeH && b3->vScroll == c->rangeV)
      ? PPU_WIDE_VIRTUAL : PPU_WIDE_HIDE;
    out->layerMode[3] = PPU_WIDE_HIDE;
    return;
  }
  if(is_battle_bg_line(p)) {
    if(line <= 224 && !p->forcedBlank) c->otherWide = 1;
    out->enabled = true;
    // BG1 is the independently scrolling foreground. Continue only the
    // silhouette touching either native edge, never unrelated repeated trees.
    // BG2 remains the normal wide background, including behind hidden objects.
    c->fgBattle = 1;
    fg_bounds(p,c);
    // Virtual callback returns the same native tile word for allowed pixels.
    out->layerMode[0] = PPU_WIDE_VIRTUAL;
    out->layerMode[1] = PPU_WIDE_NORMAL;
    // Battle backgrounds: sky/scenery rows are 400 pixels of art (x 56..455) with one filler tile repeated
    // outside; ground rows are real art across the whole 512. Only rows whose outside is filler are limited.
    const BgLayer* b2 = &p->bgLayer[1];
    int row = ((line + b2->vScroll) >> 3) & 31;
    uint16_t first = p->vram[(b2->tilemapAdr + row * 32 + 0) & 0x7fff];
    bool filler = true;
    for(int col = 0; col < 64 && filler; col++) {
      if(col == 7) col = 57;
      uint16_t t = p->vram[(b2->tilemapAdr + (col >> 5) * 0x400 + row * 32 + (col & 31)) & 0x7fff];
      if(t != first) filler = false;
    }
    // past the art's ends, show it mirrored (a seamless continuation) rather than black: the battle camera
    // pans, so the extra area can reach past the 400 pixels of art
    if(filler) { out->clipLo[1] = 56; out->clipHi[1] = 456; out->clipMirror[1] = true; }
    out->layerMode[2] = PPU_WIDE_HIDE;
    out->layerMode[3] = PPU_WIDE_HIDE;
    return;
  }
}

// Query only a finished, actually rendered map frame. Mixed battle scenes
// and incomplete/skipped frames are never eligible for adaptive cropping.
int fe4wide_frameMargins(const Snes* s, int* left, int* right) {
  *left = *right = 0;
  if(!s || !s->ppu || s->ppu->widePolicy != policy || !s->ppu->wideCtx) return 0;
  const Ctx* c = s->ppu->wideCtx;
  if(c->s != s || c->frame != s->frames || c->lastLine != 224 ||
     c->mapLines < 112 || c->otherWide) return 0;
  *left = c->leftMargin; *right = c->rightMargin;
  return 1;
}

// map tile word for world pixel (px, py): BG1 = terrain, BG3 = range overlay
static uint16_t map_tile(Ppu* p, int layer, int px, int py, bool* opaque, void* ctx) {
  Snes* s = (Snes*)ctx;
  for(int i=0; i<4; i++) if(ctx == &ctxs[i]) {
    Ctx* c=&ctxs[i];
    if(c->fgBattle && layer==0) return fg_tile(p,c,px,py,opaque);
    s=c->s;
    break;
  }
  *opaque = false;
  Bounds bd;
  py &= 0x3ff; // vertical scroll wraps (camera y = vScroll + 1)
  if(!map_bounds(s, &bd) || px < bd.x0 || py < bd.y0 || px >= bd.x1 || py >= bd.y1) return 0;
  if(layer == 2) {
    uint8_t v = s->ram[RANGE_GRID + (py >> 4) * 64 + (px >> 4)];
    if(!v) return 0;
    static const uint16_t quad[4] = { 0x4E, 0x5E, 0x4F, 0x5F }; // TL, BL, TR, BR
    *opaque = true;
    return 0x2000 | ((v & 0x80) ? 0x0C00 : 0x0800) | quad[((px >> 3) & 1) * 2 + ((py >> 3) & 1)];
  }
  // as the game's own row drawing does ($88:8EBB): cell AND mask, tile words without the priority bit
  uint16_t mask = rd16(s, MAP_MASK);
  if(!mask || mask > 0x3FF) mask = 0x3FF;
  uint16_t idx = rd16(s, MAP_GRID + (py >> 4) * MAP_GRID_ROW + (px >> 4) * 2) & mask;
  int q = ((px >> 3) & 1) * 2 + ((py >> 3) & 1);
  *opaque = true;
  return rd16(s, MAP_TILEDEFS + idx * 8 + q * 2) & 0xDFFF;
}

// ROM changes that let the game itself draw units in the extra area: the unit window
// (normally from 1 tile left of the camera, 18 tiles wide) is chosen by a flag word in ROM,
// so widescreen can be switched on and off while playing (see tools/fe4widepatch.py)
#include "fe4wide_data.h"

int fe4wide_patchRom(uint8_t* rom, int len) {
  if(!fe4patch_apply(rom, len, FE4_WIDE)) return 0;
  fe4wide_setRomFlag(rom, len, 1);
  return 1;
}

void fe4wide_setRomFlag(uint8_t* rom, int len, int on) {
  if(FE4_WIDE_FLAG + 1 < (unsigned)len) { rom[FE4_WIDE_FLAG] = on ? 1 : 0; rom[FE4_WIDE_FLAG + 1] = 0; }
}

void fe4wide_attach(Snes* snes, uint32_t* buf) {
  Ppu* p = snes->ppu;
  p->wideExt = FE4WIDE_EXT;
  p->wideBuf = buf;
  p->widePolicy = policy;
  p->wideTile = map_tile;
  Ctx* c = nctx < 4 ? &ctxs[nctx++] : &ctxs[3];
  memset(c, 0, sizeof *c); c->s = snes;
  p->wideCtx = c;
}
