#pragma once

#include <string>
#include <tuple>
#include "hostVmShared.h"
#include "PicoRam.h"
#include <fix32.h>
using namespace z8;

enum GraphicsMemoryRegion : uint32_t {
	GraphicsMemoryNone          = 0,
	GraphicsMemoryFramebuffer   = 1u << 0,
	GraphicsMemorySpriteSource  = 1u << 1,
	GraphicsMemorySubmitState   = 1u << 2,
	GraphicsMemoryRasterState   = 1u << 3,
	GraphicsMemoryScreenPalette = 1u << 4,
	GraphicsMemoryMapping       = 1u << 5,
};


class Graphics {
	public:
	// Compact input for callers that have already proved a run consists only
	// of ordinary spr(n,x,y) calls. Replaying a run through the canonical
	// blitter in one phase avoids repeatedly thrashing between VM and graphics
	// instruction footprints without changing sprite semantics.
	struct SpriteBatchItem {
		int16_t sprite;
		int16_t x;
		int16_t y;
	};

	// Map geometry derived from the two hwState bytes at 0x5f56/0x5f57.
	// mget()/mset() used to rebuild all of this on every call, and map()
	// calls mget() once per tile -- so one mapdraw paid one integer divide
	// (mapSize/mapW) per tile, which on the VR4300 is a 37-cycle stall.
	// Caching it took mget from 11.2% of the N64's Lua step to 4.5%, and
	// the step itself down 10.5%; cache misses within the step fell 25%,
	// so most of the win is the memory traffic, not the divide alone.
	struct MapGeometry {
		// The two source bytes packed as (mapMemMapping << 8) |
		// widthOfTheMap, so a stale entry is one compare to detect.
		// Revalidated against the source rather than invalidated by
		// whatever writes it: PICO-8 reaches these bytes through poke(),
		// memcpy(), reload() and cart load, and missing one writer would
		// be a silent wrong-map bug. -1 means "never computed", which no
		// real pair can produce, so the first call always misses.
		int key;

		bool bigMap;
		int mapSize;
		int mapW;
		int mapH;
		int bigMapOffset;   // 0x8000 - mapSize; only meaningful when bigMap
	};

	private:
	//deprecated
	uint8_t fontSpriteData[128 * 64];

	PicoRam* _memory;
	uint8_t* GetP8FrameBufferRaw();

	MapGeometry _mapGeometry;

	bool _mapTileKernelEnabled = true;
	bool _mapPhasedTileKernelEnabled = true;
	bool _mapDirectReadEnabled = true;

#if defined(FAKE08_GFX_CPU_CMDS)
	enum CpuCommandType : uint8_t {
		CpuCommandCls,
		CpuCommandPset,
		CpuCommandHLine,
		CpuCommandVLine,
		CpuCommandLine,
		CpuCommandRectFill,
	};

	struct CpuCommand {
		int16_t x1, y1, x2, y2;
		uint8_t type;
		uint8_t color;
	};

#if defined(FAKE08_GFX_CPU_CMD_BYTES)
	static constexpr unsigned kCpuCommandBytes = FAKE08_GFX_CPU_CMD_BYTES;
#else
	static constexpr unsigned kCpuCommandBytes = 2048;
#endif
	static constexpr unsigned kCpuCommandCapacity =
		kCpuCommandBytes / sizeof(CpuCommand);
	static_assert(kCpuCommandCapacity > 0,
	              "deferred graphics queue must hold at least one command");

	alignas(16) CpuCommand _cpuCommands[kCpuCommandCapacity];
	unsigned _cpuCommandCount = 0;
	bool _cpuCommandsEnabled = false;
	bool _cpuCommandReplay = false;
#if defined(FAKE08_GFX_SPRITE_BATCH)
	alignas(16) SpriteBatchItem _spriteCommands[32];
	unsigned _spriteCommandCount = 0;
	bool _spriteBatchEnabled = false;
	bool _spriteBatchReplay = false;
#endif

	bool cpuSolidMaterial(uint8_t &mappedColor) const;
	bool cpuQueueCommand(CpuCommandType type, int x1, int y1,
	                     int x2, int y2, uint8_t color);
	bool cpuQueueSolid(CpuCommandType type, int x1, int y1,
	                  int x2, int y2);
#if defined(FAKE08_GFX_SPRITE_BATCH)
	bool cpuQueueSprite(int sprite, int x, int y);
	void flushSpriteCommands();
#endif
	void cpuQueueCls(uint8_t color);
	void cpuReplaySolidHLine(uint8_t *screen, int x1, int x2,
	                         int y, uint8_t color);
	void cpuReplaySolidVLine(uint8_t *screen, int y1, int y2,
	                         int x, uint8_t color);
#endif

	void copySpriteToScreen(
		uint8_t* spritebuffer,
		int scr_x,
		int scr_y,
		int spr_x,
		int spr_y,
		int spr_w,
		int spr_h,
		bool flip_x,
		bool flip_y);

	void copyStretchSpriteToScreen(
		uint8_t* spritebuffer,
		int spr_x,
		int spr_y,
		int spr_w,
		int spr_h,
		int scr_x,
		int scr_y,
		int scr_w,
		int scr_h,
		bool flip_x,
		bool flip_y);

	void swap(int *x, int *y);
	void applyCameraToPoint(int *x, int *y);

	void sortPointsLtoR(int *x1, int *y1, int *x2, int *y2);

	void sortCoordsForRect(int *x1, int *y1, int *x2, int *y2);

	bool isOnScreen(int x, int y);
	bool isWithinClip(int x, int y);
	bool isXWithinClip(int x);
	bool isYWithinClip(int y);
	int clampXCoordToClip(int x);
	int clampYCoordToClip(int y);

	void _setPixelFromSprite(int x, int y, uint8_t col);
	void _setPixelFromPen(int x, int y);
	void _safeSetPixelFromPen(int x, int y);
	void _private_h_line (int x1, int x2, int y);
	void _private_v_line (int y1, int y2, int x);
	int _getRRectCutAmount(int radius, int row);

	void _invertedCircfill(int ox, int oy, int r, uint8_t col);

	public:
	const MapGeometry& getMapGeometry();

	Graphics(std::string fontdata, PicoRam* memory);

	uint8_t* GetP8FrameBuffer();
	uint8_t* GetP8SpriteSheetBuffer();
	uint8_t* GetScreenPaletteMap();

	// Classify a PICO-8 address range against the *active* framebuffer and
	// sprite mappings. Deferred renderers, RSP ownership, and profiling must
	// all agree on these ranges; hard-coding 0x0000 and 0x6000 misses upper-RAM
	// mappings and aliases. The returned value is a GraphicsMemoryRegion mask.
	uint32_t classifyMemoryRange(int address, int length) const;

#if defined(FAKE08_GFX_CPU_CMDS)
	// CPU-deferred renderer controls and semantic barriers. Geometry is queued
	// only for the compact solid/full-mask material; every other path flushes
	// and continues through the existing immediate renderer.
	void flushCpuCommands();
	// Reset/cart transitions replace the destination wholesale. Dropping the
	// pending batch is both semantically correct and avoids replaying dead work
	// through a framebuffer mapping that Reset is about to replace.
	void discardCpuCommands();
	void cpuCommandMemoryRead(int address, int length);
	void cpuCommandMemoryWrite(int address, int length);
	void setCpuCommandsEnabled(bool enabled);
	bool cpuCommandsEnabled() const { return _cpuCommandsEnabled; }
	unsigned cpuCommandsPending() const {
		return _cpuCommandCount
#if defined(FAKE08_GFX_SPRITE_BATCH)
		     + _spriteCommandCount
#endif
		     ;
	}
#if defined(FAKE08_GFX_SPRITE_BATCH)
	void setSpriteBatchEnabled(bool enabled);
	bool spriteBatchEnabled() const { return _spriteBatchEnabled; }
#endif
#endif

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	// Stage-0 command-stream simulation. These only account for hypothetical
	// barriers; the immediate renderer remains authoritative and unchanged.
	void n64CommandCensusMemoryRead(int address, int length);
	void n64CommandCensusMemoryWrite(int address, int length);
	void n64CommandCensusText(uint32_t bytes, uint32_t glyphs,
	                         uint32_t rows, uint32_t controls,
	                         uint32_t cpuTicks, bool eligible);
	void n64CommandCensusEndFrame();
#endif

	bool isColorTransparent(uint8_t color);
	uint8_t getDrawPalMappedColor(uint8_t color);
	uint8_t getScreenPalMappedColor(uint8_t color);

	void cls();
	void cls(uint8_t color);

	void pset(int x, int y);
	void pset(int x, int y, uint8_t col);
#if defined(__N64__) && defined(FAKE08_LUA_TRACE_JIT)
	// Guarded trace specialization for the overwhelmingly common numeric
	// pset() fast-C call. Its definition lives with the generated-code handlers
	// so the complete path has a stable VR4300 I-cache color.
	void n64TracePset(int x, int y, bool hasColor, uint8_t col);
#endif
	uint8_t pget(int x, int y);

	uint8_t color();
	uint8_t color(uint8_t c);

	void line ();
	void line (uint8_t col);
	void line (int x1, int y1);
	void line (int x1, int y1, uint8_t col);
	void line (int x1, int y1, int x2, int y2);
	void line (int x1, int y1, int x2, int y2, uint8_t col);

	void tline(int x0, int y0, int x1, int y1, fix32 mx, fix32 my);
	void tline(int x0, int y0, int x1, int y1, fix32 mx, fix32 my, fix32 mdx, fix32 mdy);

	void circ(int ox, int oy);
	void circ(int ox, int oy, int r);
	void circ(int ox, int oy, int r, uint8_t col);
	void circfill(int ox, int oy);
	void circfill(int ox, int oy, int r);
	void circfill(int ox, int oy, int r, uint8_t col);

	void oval(int x0, int y0, int x1, int y1);
	void oval(int x0, int y0, int x1, int y1, uint8_t col);

	void ovalfill(int x0, int y0, int x1, int y1);
	void ovalfill(int x0, int y0, int x1, int y1, uint8_t col);

	void rect(int x1, int y1, int x2, int y2);
	void rect(int x1, int y1, int x2, int y2, uint8_t col);
	void rectfill(int x1, int y1, int x2, int y2);
	void rectfill(int x1, int y1, int x2, int y2, uint8_t col);

	void rrect(int x, int y, int w, int h, int r);
	void rrect(int x, int y, int w, int h, int r, uint8_t col);
	void rrectfill(int x, int y, int w, int h, int r);
	void rrectfill(int x, int y, int w, int h, int r, uint8_t col);

	fix32 fillp(fix32 pat);

	int drawCharacter(
		uint8_t ch,
		int x,
		int y,
		uint8_t fgColor,
		uint8_t bgColor,
		uint8_t printMode = 0,
		int forceCharWidth = -1,
		int forceCharHeight = -1);
		
	std::tuple<int, int> drawCharacterFromBytes(
		uint8_t chBytes[],
		int x,
		int y,
		uint8_t fgColor,
		uint8_t bgColor,
		uint8_t printMode,
		uint8_t charWidth,
		uint8_t charHeight);

	void spr(
		int n,
		int x,
		int y,
		fix32 w,
		fix32 h,
		bool flip_x,
		bool flip_y);
	void drawSpriteBatch(const SpriteBatchItem* items, unsigned count);

	void sspr(
        int sx,
        int sy,
        int sw,
        int sh,
        int dx,
        int dy,
        int dw,
        int dh,
        bool flip_x,
        bool flip_y);

	bool fget(uint8_t n, uint8_t f);
	uint8_t fget(uint8_t n);
	void fset(uint8_t n, uint8_t f, bool v);
	void fset(uint8_t n, uint8_t v);

	uint8_t sget(uint8_t x, uint8_t y);
	void sset(uint8_t x, uint8_t y, uint8_t c);

	std::tuple<int16_t, int16_t> camera();
	std::tuple<int16_t, int16_t> camera(int16_t x, int16_t y);

	std::tuple<uint8_t, uint8_t, uint8_t, uint8_t> clip();
	std::tuple<uint8_t, uint8_t, uint8_t, uint8_t> clip(int x, int y, int w, int h);

	uint8_t mget(int celx, int cely);
	void mset(int celx, int cely, uint8_t snum);

	void map(int celx, int cely, int sx, int sy, int celw, int celh);
	void map(int celx, int cely, int sx, int sy, int celw, int celh, uint8_t layer);
	void setMapTileKernelEnabled(bool enabled) {
		_mapTileKernelEnabled = enabled;
	}
	void setMapPhasedTileKernelEnabled(bool enabled) {
		_mapPhasedTileKernelEnabled = enabled;
	}
	void setMapDirectReadEnabled(bool enabled) {
		_mapDirectReadEnabled = enabled;
	}

	void pal();
	void pal(uint8_t p);
	uint8_t pal(uint8_t c0, uint8_t c1, uint8_t p);
	void palt();
	bool palt(uint8_t c0, bool t);

	std::tuple<uint8_t, uint8_t> cursor();
	std::tuple<uint8_t, uint8_t> cursor(int x, int y);
	std::tuple<uint8_t, uint8_t> cursor(int x, int y, uint8_t col);

};
