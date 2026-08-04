#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <algorithm>
#include <climits>
#include <vector>
#include <tuple>
using namespace std;

#include "graphics.h"
#include "hostVmShared.h"
#include "nibblehelpers.h"
#include "mathhelpers.h"
#include "fontdata.h"

#include "stringToDataHelpers.h"

#include "logger.h"

#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
#include "../platform/n64/source/GraphicsRsp.h"
#endif

#include <fix32.h>
using namespace z8;

namespace {
#if defined(__N64__)
volatile uint8_t g_rectSolidFastMode =
#if defined(FAKE08_RECT_SOLID_FAST_OFF)
    2;
#else
    1;
#endif
#else
constexpr uint8_t g_rectSolidFastMode = 1;
#endif

#if defined(__N64__)
volatile uint8_t g_lineDirectFastMode =
#if defined(FAKE08_LINE_DIRECT_FAST_OFF)
    2;
#else
    1;
#endif
#else
constexpr uint8_t g_lineDirectFastMode = 1;
#endif

#if defined(FAKE08_GFX_CPU_CMDS)
#if defined(__N64__)
volatile uint8_t g_cpuCommandDefaultMode =
#if defined(FAKE08_GFX_CPU_CMDS_OFF)
    2;
#else
    1;
#endif
#else
constexpr uint8_t g_cpuCommandDefaultMode = 2;
#endif
#endif

#if defined(FAKE08_GFX_SPRITE_BATCH)
#if defined(__N64__)
volatile uint8_t g_spriteBatchDefaultMode =
#if defined(FAKE08_GFX_SPRITE_BATCH_OFF)
	2;
#else
	1;
#endif
#else
constexpr uint8_t g_spriteBatchDefaultMode = 2;
#endif
#endif

#if defined(__N64__)
volatile uint8_t g_mapTileKernelDefaultMode =
#if defined(FAKE08_MAP_TILE_KERNEL_OFF)
	2;
#else
	1;
#endif
#else
constexpr uint8_t g_mapTileKernelDefaultMode = 1;
#endif

#if defined(__N64__)
volatile uint8_t g_mapPhasedTileKernelDefaultMode =
#if defined(FAKE08_MAP_PHASED_TILE_OFF)
	2;
#else
	1;
#endif
#else
constexpr uint8_t g_mapPhasedTileKernelDefaultMode = 1;
#endif

#if defined(__N64__)
volatile uint8_t g_mapDirectReadDefaultMode =
#if defined(FAKE08_MAP_DIRECT_READ_OFF)
	2;
#else
	1;
#endif
#else
constexpr uint8_t g_mapDirectReadDefaultMode = 1;
#endif

static bool picoRangesOverlap(int address, int length,
                              int regionAddress, int regionLength) {
	if (length <= 0 || regionLength <= 0) return false;
	const int64_t end = (int64_t)address + (int64_t)length;
	const int64_t regionEnd = (int64_t)regionAddress + regionLength;
	return (int64_t)address < regionEnd && end > regionAddress;
}

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
enum CensusOp : uint8_t {
	CensusCls,
	CensusPset,
	CensusHLine,
	CensusVLine,
	CensusDLine,
	CensusRectFill,
	CensusBlit,
	CensusOpCount,
};

enum CensusBarrier : uint8_t {
	CensusBarrierFrame,
	CensusBarrierPget,
	CensusBarrierMemoryRead,
	CensusBarrierFramebufferWrite,
	CensusBarrierSourceWrite,
	CensusBarrierMapping,
	CensusBarrierUnsupported,
	CensusBarrierCount,
};

enum CensusFallback : uint8_t {
	CensusFallbackText,
	CensusFallbackStretch,
	CensusFallbackShape,
	CensusFallbackTline,
	CensusFallbackAlias,
	CensusFallbackCount,
};

enum CensusStateDomain : uint8_t {
	CensusStateFill = 1,
	CensusStateBlit = 2,
	CensusStateAll = CensusStateFill | CensusStateBlit,
};

struct CensusOpStats {
	uint32_t calls;
	uint32_t eligible;
	uint64_t pixels;
	uint64_t eligiblePixels;
	uint32_t bytes;
};

struct CensusFallbackStats {
	uint32_t calls;
	uint64_t pixels;
};

struct CensusQueue {
	uint32_t bytes;
	uint32_t commands;
	uint32_t highWater;
	uint32_t fullFlushes;
};

struct GraphicsCommandCensus {
	CensusOpStats ops[CensusOpCount];
	uint32_t barriers[CensusBarrierCount];
	uint32_t forcedBarriers[CensusBarrierCount];
	uint32_t barrierCommands;
	uint32_t barrierBytes;
	uint32_t batchHistogram[257];
	uint32_t batches;
	uint32_t batchedCommands;
	uint32_t commandsInBatches16;
	uint32_t commandsInBatches32;
	uint32_t frames;
	uint32_t framesWithoutMidBarrier;
	uint32_t midBarriersThisFrame;
	uint32_t unsupportedCalls;
	CensusFallbackStats fallbacks[CensusFallbackCount];
	uint32_t submitStateChanges;
	uint32_t rasterStateChanges;
	uint32_t stateRecords;
	uint32_t stateBytes;
	uint32_t clsDroppedCommands;
	uint32_t psetMergeCandidates;
	uint32_t rectMergeCandidates;
	uint32_t sourceAliases;
	uint32_t textRuns;
	uint32_t textEligibleRuns;
	uint32_t textBytes;
	uint32_t textEligibleBytes;
	uint32_t textGlyphs;
	uint32_t textControls;
	uint32_t textRows;
	uint64_t textCpuTicks;
	uint32_t pendingBlits;
	uint8_t dirtyState;
	uint32_t materialGeneration;
	CensusQueue queues[3];
	bool lastValid;
	CensusOp lastOp;
	int lastX1, lastY1, lastX2, lastY2;
	uint32_t lastMaterialGeneration;
};

static GraphicsCommandCensus g_commandCensus;
static constexpr uint32_t kCensusQueueCapacity[3] = { 1024, 2048, 4096 };
static constexpr uint32_t kCensusOpBytes[CensusOpCount] = {
	8, 8, 8, 8, 8, 8, 16
};

static uint32_t censusClampPixels(uint64_t pixels) {
	return pixels > UINT32_MAX ? UINT32_MAX : (uint32_t)pixels;
}

static uint64_t censusMagnitude(int64_t value) {
	return value < 0 ? (uint64_t)-value : (uint64_t)value;
}

static uint32_t censusArea(int64_t width, int64_t height) {
	if (width <= 0 || height <= 0) return 0;
	return censusClampPixels((uint64_t)width * (uint64_t)height);
}

static void censusReset() {
	memset(&g_commandCensus, 0, sizeof(g_commandCensus));
	g_commandCensus.dirtyState = CensusStateAll;
}

static uint32_t censusBatchPercentile(unsigned numerator,
                                      unsigned denominator) {
	if (g_commandCensus.batches == 0) return 0;
	uint32_t target = (g_commandCensus.batches * numerator + denominator - 1)
	                / denominator;
	uint32_t seen = 0;
	for (uint32_t commands = 0; commands < 257; ++commands) {
		seen += g_commandCensus.batchHistogram[commands];
		if (seen >= target) return commands;
	}
	return 256;
}

static void censusRecordBatch(uint32_t commands) {
	if (commands == 0) return;
	++g_commandCensus.batchHistogram[commands < 256 ? commands : 256];
	++g_commandCensus.batches;
	g_commandCensus.batchedCommands += commands;
	if (commands >= 16) g_commandCensus.commandsInBatches16 += commands;
	if (commands >= 32) g_commandCensus.commandsInBatches32 += commands;
}

static void censusClearPending() {
	for (CensusQueue &queue : g_commandCensus.queues) {
		queue.bytes = 0;
		queue.commands = 0;
	}
	g_commandCensus.pendingBlits = 0;
	g_commandCensus.lastValid = false;
	g_commandCensus.dirtyState = CensusStateAll;
}

static void censusBarrier(CensusBarrier reason) {
	++g_commandCensus.barriers[reason];
	CensusQueue const &primary = g_commandCensus.queues[2];
	if (primary.commands != 0) {
		++g_commandCensus.forcedBarriers[reason];
		g_commandCensus.barrierCommands += primary.commands;
		g_commandCensus.barrierBytes += primary.bytes;
		censusRecordBatch(primary.commands);
		if (reason != CensusBarrierFrame)
			++g_commandCensus.midBarriersThisFrame;
	}
	censusClearPending();
}

static void censusMarkSubmitState() {
	++g_commandCensus.submitStateChanges;
}

static void censusMarkRasterState(uint8_t domains) {
	++g_commandCensus.rasterStateChanges;
	g_commandCensus.dirtyState |= domains;
	++g_commandCensus.materialGeneration;
}

static void censusAddBytes(uint32_t bytes, CensusOp op) {
	for (int i = 0; i < 3; ++i) {
		CensusQueue &queue = g_commandCensus.queues[i];
		if (queue.commands != 0 && queue.bytes + bytes > kCensusQueueCapacity[i]) {
			++queue.fullFlushes;
			if (i == 2) {
				censusRecordBatch(queue.commands);
				g_commandCensus.pendingBlits = 0;
				g_commandCensus.lastValid = false;
				g_commandCensus.dirtyState = CensusStateAll;
			}
			queue.bytes = 0;
			queue.commands = 0;
		}
		queue.bytes += bytes;
		++queue.commands;
		queue.highWater = max(queue.highWater, queue.bytes);
	}
	if (op == CensusBlit) ++g_commandCensus.pendingBlits;
}

static void censusCommand(CensusOp op, bool eligible, uint32_t pixels,
	                      int x1, int y1, int x2, int y2) {
	CensusOpStats &stats = g_commandCensus.ops[op];
	++stats.calls;
	stats.pixels += pixels;
	if (!eligible) {
		if (op == CensusBlit) {
			++g_commandCensus.sourceAliases;
			++g_commandCensus.fallbacks[CensusFallbackAlias].calls;
			g_commandCensus.fallbacks[CensusFallbackAlias].pixels += pixels;
		}
		censusBarrier(CensusBarrierUnsupported);
		return;
	}
	++stats.eligible;
	stats.eligiblePixels += pixels;

	if (op == CensusCls) {
		g_commandCensus.clsDroppedCommands +=
			g_commandCensus.queues[2].commands;
		for (CensusQueue &queue : g_commandCensus.queues) {
			queue.bytes = 0;
			queue.commands = 0;
		}
		g_commandCensus.pendingBlits = 0;
		g_commandCensus.lastValid = false;
		g_commandCensus.dirtyState = CensusStateAll;
	}

	uint8_t const requiredState = op == CensusBlit ? CensusStateBlit
	                            : op == CensusCls ? 0 : CensusStateFill;
	uint32_t stateBytes = 0;
	if (g_commandCensus.dirtyState & requiredState) {
		// Fill material is pen + two mapped colors + pattern + masks. A blit
		// needs the complete 16-entry mapped/transparency palette.
		stateBytes = requiredState == CensusStateBlit ? 24 : 12;
		++g_commandCensus.stateRecords;
		g_commandCensus.stateBytes += stateBytes;
		g_commandCensus.dirtyState &= ~requiredState;
	}

	if (g_commandCensus.lastValid &&
	    g_commandCensus.lastMaterialGeneration ==
	        g_commandCensus.materialGeneration) {
		if (op == CensusPset && g_commandCensus.lastOp == CensusPset &&
		    y1 == g_commandCensus.lastY1 &&
		    x1 == g_commandCensus.lastX2 + 1)
			++g_commandCensus.psetMergeCandidates;
		if (op == CensusRectFill &&
		    g_commandCensus.lastOp == CensusRectFill) {
			bool const horizontal = y1 == g_commandCensus.lastY1 &&
				y2 == g_commandCensus.lastY2 &&
				x1 <= g_commandCensus.lastX2 + 1 &&
				x2 >= g_commandCensus.lastX1 - 1;
			bool const vertical = x1 == g_commandCensus.lastX1 &&
				x2 == g_commandCensus.lastX2 &&
				y1 <= g_commandCensus.lastY2 + 1 &&
				y2 >= g_commandCensus.lastY1 - 1;
			if (horizontal || vertical)
				++g_commandCensus.rectMergeCandidates;
		}
	}

	uint32_t const bytes = kCensusOpBytes[op] + stateBytes;
	stats.bytes += bytes;
	censusAddBytes(bytes, op);
	g_commandCensus.lastValid = true;
	g_commandCensus.lastOp = op;
	g_commandCensus.lastX1 = x1;
	g_commandCensus.lastY1 = y1;
	g_commandCensus.lastX2 = x2;
	g_commandCensus.lastY2 = y2;
	g_commandCensus.lastMaterialGeneration =
		g_commandCensus.materialGeneration;
}

static void censusUnsupported(CensusFallback kind, uint32_t pixels) {
	++g_commandCensus.unsupportedCalls;
	++g_commandCensus.fallbacks[kind].calls;
	g_commandCensus.fallbacks[kind].pixels += pixels;
	censusBarrier(CensusBarrierUnsupported);
}

static void censusDump() {
	uint32_t commandCalls = 0, eligible = 0, bytes = 0;
	uint64_t eligiblePixels = 0, fallbackPixels = 0;
	for (CensusOpStats const &op : g_commandCensus.ops) {
		commandCalls += op.calls;
		eligible += op.eligible;
		bytes += op.bytes;
		eligiblePixels += op.eligiblePixels;
	}
	for (CensusFallbackStats const &fallback : g_commandCensus.fallbacks)
		fallbackPixels += fallback.pixels;
	uint32_t const stage1 = g_commandCensus.ops[CensusCls].eligible +
		g_commandCensus.ops[CensusPset].eligible +
		g_commandCensus.ops[CensusHLine].eligible +
		g_commandCensus.ops[CensusVLine].eligible +
		g_commandCensus.ops[CensusRectFill].eligible;
	uint32_t const noMidPct = g_commandCensus.frames == 0 ? 0 :
		(100 * g_commandCensus.framesWithoutMidBarrier) /
		g_commandCensus.frames;
	uint32_t const batch16Pct = g_commandCensus.batchedCommands == 0 ? 0 :
		(100 * g_commandCensus.commandsInBatches16) /
		g_commandCensus.batchedCommands;
	uint32_t const batch32Pct = g_commandCensus.batchedCommands == 0 ? 0 :
		(100 * g_commandCensus.commandsInBatches32) /
		g_commandCensus.batchedCommands;
	uint64_t const allPixels = eligiblePixels + fallbackPixels;
	uint32_t const eligiblePixelPct = allPixels == 0 ? 0 :
		(uint32_t)(100 * eligiblePixels / allPixels);

	Logger_Write(
		"gfxcmd census: frames=%lu calls=%lu eligible=%lu stage1=%lu "
		"pixels=%llu/%llu(%lu%%) bytes=%lu batches=%lu p10=%lu median=%lu "
		"batch16=%lu%% batch32=%lu%% no_mid=%lu%%\n",
		(unsigned long)g_commandCensus.frames,
		(unsigned long)(commandCalls + g_commandCensus.unsupportedCalls),
		(unsigned long)eligible, (unsigned long)stage1,
		(unsigned long long)eligiblePixels, (unsigned long long)allPixels,
		(unsigned long)eligiblePixelPct, (unsigned long)bytes,
		(unsigned long)g_commandCensus.batches,
		(unsigned long)censusBatchPercentile(1, 10),
		(unsigned long)censusBatchPercentile(1, 2),
		(unsigned long)batch16Pct, (unsigned long)batch32Pct,
		(unsigned long)noMidPct);
	Logger_Write(
		"gfxcmd ops: cls=%lu/%lu pset=%lu/%lu hline=%lu/%lu "
		"vline=%lu/%lu dline=%lu/%lu rectfill=%lu/%lu blit=%lu/%lu "
		"fallback=%lu\n",
		(unsigned long)g_commandCensus.ops[CensusCls].calls,
		(unsigned long)g_commandCensus.ops[CensusCls].eligible,
		(unsigned long)g_commandCensus.ops[CensusPset].calls,
		(unsigned long)g_commandCensus.ops[CensusPset].eligible,
		(unsigned long)g_commandCensus.ops[CensusHLine].calls,
		(unsigned long)g_commandCensus.ops[CensusHLine].eligible,
		(unsigned long)g_commandCensus.ops[CensusVLine].calls,
		(unsigned long)g_commandCensus.ops[CensusVLine].eligible,
		(unsigned long)g_commandCensus.ops[CensusDLine].calls,
		(unsigned long)g_commandCensus.ops[CensusDLine].eligible,
		(unsigned long)g_commandCensus.ops[CensusRectFill].calls,
		(unsigned long)g_commandCensus.ops[CensusRectFill].eligible,
		(unsigned long)g_commandCensus.ops[CensusBlit].calls,
		(unsigned long)g_commandCensus.ops[CensusBlit].eligible,
		(unsigned long)g_commandCensus.unsupportedCalls);
	Logger_Write(
		"gfxcmd text: runs=%lu eligible=%lu bytes=%lu/%lu glyphs=%lu "
		"rows=%lu controls=%lu cpu_ticks=%llu\n",
		(unsigned long)g_commandCensus.textRuns,
		(unsigned long)g_commandCensus.textEligibleRuns,
		(unsigned long)g_commandCensus.textBytes,
		(unsigned long)g_commandCensus.textEligibleBytes,
		(unsigned long)g_commandCensus.textGlyphs,
		(unsigned long)g_commandCensus.textRows,
		(unsigned long)g_commandCensus.textControls,
		(unsigned long long)g_commandCensus.textCpuTicks);
	Logger_Write(
		"gfxcmd fallbacks: text=%lu/%llu stretch=%lu/%llu shape=%lu/%llu "
		"tline=%lu/%llu alias=%lu/%llu\n",
		(unsigned long)g_commandCensus.fallbacks[CensusFallbackText].calls,
		(unsigned long long)g_commandCensus.fallbacks[CensusFallbackText].pixels,
		(unsigned long)g_commandCensus.fallbacks[CensusFallbackStretch].calls,
		(unsigned long long)g_commandCensus.fallbacks[CensusFallbackStretch].pixels,
		(unsigned long)g_commandCensus.fallbacks[CensusFallbackShape].calls,
		(unsigned long long)g_commandCensus.fallbacks[CensusFallbackShape].pixels,
		(unsigned long)g_commandCensus.fallbacks[CensusFallbackTline].calls,
		(unsigned long long)g_commandCensus.fallbacks[CensusFallbackTline].pixels,
		(unsigned long)g_commandCensus.fallbacks[CensusFallbackAlias].calls,
		(unsigned long long)g_commandCensus.fallbacks[CensusFallbackAlias].pixels);
	Logger_Write(
		"gfxcmd barriers: frame=%lu/%lu pget=%lu/%lu memread=%lu/%lu "
		"fbwrite=%lu/%lu sourcewrite=%lu/%lu mapping=%lu/%lu "
		"fallback=%lu/%lu forced_cmds=%lu forced_bytes=%lu\n",
		(unsigned long)g_commandCensus.barriers[CensusBarrierFrame],
		(unsigned long)g_commandCensus.forcedBarriers[CensusBarrierFrame],
		(unsigned long)g_commandCensus.barriers[CensusBarrierPget],
		(unsigned long)g_commandCensus.forcedBarriers[CensusBarrierPget],
		(unsigned long)g_commandCensus.barriers[CensusBarrierMemoryRead],
		(unsigned long)g_commandCensus.forcedBarriers[CensusBarrierMemoryRead],
		(unsigned long)g_commandCensus.barriers[CensusBarrierFramebufferWrite],
		(unsigned long)g_commandCensus.forcedBarriers[CensusBarrierFramebufferWrite],
		(unsigned long)g_commandCensus.barriers[CensusBarrierSourceWrite],
		(unsigned long)g_commandCensus.forcedBarriers[CensusBarrierSourceWrite],
		(unsigned long)g_commandCensus.barriers[CensusBarrierMapping],
		(unsigned long)g_commandCensus.forcedBarriers[CensusBarrierMapping],
		(unsigned long)g_commandCensus.barriers[CensusBarrierUnsupported],
		(unsigned long)g_commandCensus.forcedBarriers[CensusBarrierUnsupported],
		(unsigned long)g_commandCensus.barrierCommands,
		(unsigned long)g_commandCensus.barrierBytes);
	Logger_Write(
		"gfxcmd queues: q1_full=%lu q1_hi=%lu q2_full=%lu q2_hi=%lu "
		"q4_full=%lu q4_hi=%lu state=%lu/%lu submit_state=%lu "
		"raster_state=%lu cls_drop=%lu pset_merge=%lu rect_merge=%lu "
		"source_alias=%lu\n",
		(unsigned long)g_commandCensus.queues[0].fullFlushes,
		(unsigned long)g_commandCensus.queues[0].highWater,
		(unsigned long)g_commandCensus.queues[1].fullFlushes,
		(unsigned long)g_commandCensus.queues[1].highWater,
		(unsigned long)g_commandCensus.queues[2].fullFlushes,
		(unsigned long)g_commandCensus.queues[2].highWater,
		(unsigned long)g_commandCensus.stateRecords,
		(unsigned long)g_commandCensus.stateBytes,
		(unsigned long)g_commandCensus.submitStateChanges,
		(unsigned long)g_commandCensus.rasterStateChanges,
		(unsigned long)g_commandCensus.clsDroppedCommands,
		(unsigned long)g_commandCensus.psetMergeCandidates,
		(unsigned long)g_commandCensus.rectMergeCandidates,
		(unsigned long)g_commandCensus.sourceAliases);
}
#endif
}

//call initialize to make sure defaults are correct
Graphics::Graphics(std::string fontdata, PicoRam* memory) {
	_memory = memory;

#if defined(FAKE08_GFX_CPU_CMDS)
	_cpuCommandsEnabled = g_cpuCommandDefaultMode == 1;
#if defined(FAKE08_GFX_SPRITE_BATCH)
	_spriteBatchEnabled = g_spriteBatchDefaultMode == 1;
#endif
#endif
	_mapTileKernelEnabled = g_mapTileKernelDefaultMode == 1;
	_mapPhasedTileKernelEnabled = g_mapPhasedTileKernelDefaultMode == 1;
	_mapDirectReadEnabled = g_mapDirectReadDefaultMode == 1;

	_mapGeometry.key = -1;

	copy_string_to_sprite_memory(fontSpriteData, fontdata);

	//set default clip
	clip();
	pal();
	color();

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusReset();
#endif
}

// Upper memory mapping: 0x80->0x8000, 0xA0->0xA000, 0xC0->0xC000, 0xE0->0xE000
// Mapping values are in 256-byte increments, userData starts at 0x8000
// offset = (mapping << 8) - 0x8000 = (mapping - 0x80) << 8
uint8_t* Graphics::GetP8FrameBufferRaw(){
	uint8_t mapping = _memory->hwState.screenDataMemMapping;
	if (mapping == 0) {
		return _memory->spriteSheetData;
	} else if (mapping == 0x60) {
		return _memory->screenBuffer;
	} else if (mapping >= 0x80) {
		
		int offset = (mapping - 0x80) << 8;
		return _memory->userData + offset;
	}
	return _memory->screenBuffer;
}

uint8_t* Graphics::GetP8FrameBuffer(){
#if defined(FAKE08_GFX_CPU_CMDS)
	flushCpuCommands();
#endif
#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
	n64_graphics_rsp_sync_for_cpu();
#endif
	return GetP8FrameBufferRaw();
}

uint8_t* Graphics::GetP8SpriteSheetBuffer(){
	uint8_t mapping = _memory->hwState.spriteSheetMemMapping;
#if defined(FAKE08_GFX_CPU_CMDS)
	int const sourceBase = mapping == 0 ? 0 : mapping == 0x60 ? 0x6000
	                     : mapping >= 0x80 ? (int)mapping << 8 : 0;
	cpuCommandMemoryRead(sourceBase, 0x2000);
#endif
#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
	if (mapping == 0x60)
		n64_graphics_rsp_sync_for_cpu();
#endif
	if (mapping == 0) {
		return _memory->spriteSheetData;
	} else if (mapping == 0x60) {
		return _memory->screenBuffer;
	} else if (mapping >= 0x80) {
		int offset = (mapping - 0x80) << 8;
		return _memory->userData + offset;
	}
	return _memory->spriteSheetData;
}

uint8_t* Graphics::GetScreenPaletteMap(){
	return _memory->drawState.screenPaletteMap;
}

uint32_t Graphics::classifyMemoryRange(int address, int length) const {
	if (length <= 0) return GraphicsMemoryNone;

	auto mappedBase = [](uint8_t mapping, int ordinaryBase) {
		if (mapping == 0x00) return 0x0000;
		if (mapping == 0x60) return 0x6000;
		if (mapping >= 0x80) return (int)mapping << 8;
		return ordinaryBase;
	};

	uint32_t regions = GraphicsMemoryNone;
	int const framebuffer = mappedBase(
		_memory->hwState.screenDataMemMapping, 0x6000);
	int const spriteSource = mappedBase(
		_memory->hwState.spriteSheetMemMapping, 0x0000);
	if (picoRangesOverlap(address, length, framebuffer, 0x2000))
		regions |= GraphicsMemoryFramebuffer;
	if (picoRangesOverlap(address, length, spriteSource, 0x2000))
		regions |= GraphicsMemorySpriteSource;

	// Submission-only state is consumed while normalizing commands. Raster
	// state must be serialized for replay. Keep screen palette separate: it is
	// consumed by Host::drawFrame after all commands have materialized pixels.
	if (picoRangesOverlap(address, length, 0x5f20, 0x11) ||
	    picoRangesOverlap(address, length, 0x5f35, 0x0b))
		regions |= GraphicsMemorySubmitState;
	if (picoRangesOverlap(address, length, 0x5f00, 0x10) ||
	    picoRangesOverlap(address, length, 0x5f25, 0x01) ||
	    picoRangesOverlap(address, length, 0x5f31, 0x04) ||
	    picoRangesOverlap(address, length, 0x5f5e, 0x01))
		regions |= GraphicsMemoryRasterState;
	if (picoRangesOverlap(address, length, 0x5f10, 0x10))
		regions |= GraphicsMemoryScreenPalette;
	if (picoRangesOverlap(address, length, 0x5f54, 0x02))
		regions |= GraphicsMemoryMapping;
	return regions;
}

#if defined(FAKE08_GFX_CPU_CMDS)
bool Graphics::cpuSolidMaterial(uint8_t &mappedColor) const {
	if (!_cpuCommandsEnabled || _cpuCommandReplay ||
	    _memory->hwState.colorBitmask != 0xff ||
	    _memory->drawState.fillPattern[0] != 0 ||
	    _memory->drawState.fillPattern[1] != 0)
		return false;
	mappedColor = _memory->drawState.drawPaletteMap[
		_memory->drawState.color & 0x0f] & 0x0f;
	return true;
}

bool Graphics::cpuQueueCommand(CpuCommandType type, int x1, int y1,
	                            int x2, int y2, uint8_t color) {
	if (x1 < -32768 || x1 > 32767 || y1 < -32768 || y1 > 32767 ||
	    x2 < -32768 || x2 > 32767 || y2 < -32768 || y2 > 32767)
		return false;
	if (_cpuCommandCount == kCpuCommandCapacity)
		flushCpuCommands();
	CpuCommand &command = _cpuCommands[_cpuCommandCount++];
	command.x1 = (int16_t)x1;
	command.y1 = (int16_t)y1;
	command.x2 = (int16_t)x2;
	command.y2 = (int16_t)y2;
	command.type = type;
	command.color = color & 0x0f;
	return true;
}

bool Graphics::cpuQueueSolid(CpuCommandType type, int x1, int y1,
	                          int x2, int y2) {
	uint8_t color;
	return cpuSolidMaterial(color) &&
	       cpuQueueCommand(type, x1, y1, x2, y2, color);
}

#if defined(FAKE08_GFX_SPRITE_BATCH)
bool Graphics::cpuQueueSprite(int sprite, int x, int y) {
	if (!_spriteBatchEnabled || _spriteBatchReplay ||
	    sprite < -32768 || sprite > 32767 ||
	    x < -32768 || x > 32767 || y < -32768 || y > 32767)
		return false;
	// Keep the submission footprint bounded to six cache lines. A larger queue
	// extends the phase but starts displacing the VM state it is meant to keep
	// hot; the typed trace ceiling test selected 32 as the conservative chunk.
	if (_spriteCommandCount == 32) flushSpriteCommands();
	SpriteBatchItem &item = _spriteCommands[_spriteCommandCount++];
	item.sprite = (int16_t)sprite;
	item.x = (int16_t)x;
	item.y = (int16_t)y;
	return true;
}

void Graphics::flushSpriteCommands() {
	if (_spriteCommandCount == 0 || _spriteBatchReplay) return;
	_spriteBatchReplay = true;
	for (unsigned i = 0; i < _spriteCommandCount; ++i) {
		SpriteBatchItem const &item = _spriteCommands[i];
		spr(item.sprite, item.x, item.y,
		    fix32(1), fix32(1), false, false);
	}
	_spriteCommandCount = 0;
	_spriteBatchReplay = false;
}
#endif

void Graphics::cpuQueueCls(uint8_t color) {
	// CLS overwrites every pixel in the active destination, so all older
	// deferred pixel work is dead. Observation/mapping barriers have already
	// materialized work that could not legally be discarded.
	_cpuCommandCount = 0;
	cpuQueueCommand(CpuCommandCls, 0, 0, 127, 127, color);
}

void Graphics::cpuReplaySolidHLine(uint8_t *screen, int x1, int x2,
	                                int y, uint8_t color) {
	if (x1 > x2) std::swap(x1, x2);
	uint8_t *const row = screen + (y << 6);
	if (x1 == x2) {
		uint8_t &pixel = row[x1 >> 1];
		pixel = (x1 & 1) ? (uint8_t)((pixel & 0x0f) | (color << 4))
		                 : (uint8_t)((pixel & 0xf0) | color);
		return;
	}
	if (x1 & 1) {
		uint8_t &pixel = row[x1 >> 1];
		pixel = (uint8_t)((pixel & 0x0f) | (color << 4));
		++x1;
	}
	if ((x2 & 1) == 0) {
		uint8_t &pixel = row[x2 >> 1];
		pixel = (uint8_t)((pixel & 0xf0) | color);
		--x2;
	}
	if (x1 <= x2)
		memset(row + (x1 >> 1), color * 0x11, (size_t)(x2 - x1 + 1) >> 1);
}

void Graphics::cpuReplaySolidVLine(uint8_t *screen, int y1, int y2,
	                                int x, uint8_t color) {
	if (y1 > y2) std::swap(y1, y2);
	uint8_t const keepMask = (x & 1) ? 0x0f : 0xf0;
	uint8_t const nibble = (x & 1) ? (uint8_t)(color << 4) : color;
	for (int y = y1; y <= y2; ++y) {
		uint8_t &pixel = screen[(y << 6) | (x >> 1)];
		pixel = (uint8_t)((pixel & keepMask) | nibble);
	}
}

void Graphics::flushCpuCommands() {
#if defined(FAKE08_GFX_SPRITE_BATCH)
	flushSpriteCommands();
#endif
	if (_cpuCommandCount == 0 || _cpuCommandReplay) return;
	_cpuCommandReplay = true;
	uint8_t *const screen = GetP8FrameBufferRaw();
	for (unsigned i = 0; i < _cpuCommandCount; ++i) {
		CpuCommand const &command = _cpuCommands[i];
		switch ((CpuCommandType)command.type) {
		case CpuCommandCls:
			memset(screen, command.color * 0x11, 0x2000);
			break;
		case CpuCommandPset:
			cpuReplaySolidHLine(screen, command.x1, command.x1,
			                        command.y1, command.color);
			break;
		case CpuCommandHLine:
			cpuReplaySolidHLine(screen, command.x1, command.x2,
			                        command.y1, command.color);
			break;
		case CpuCommandVLine:
			cpuReplaySolidVLine(screen, command.y1, command.y2,
			                        command.x1, command.color);
			break;
		case CpuCommandLine: {
			int x = command.x1, y = command.y1;
			int const xEnd = command.x2, yEnd = command.y2;
			int const dx = abs(xEnd - x), sx = x < xEnd ? 1 : -1;
			int const dy = -abs(yEnd - y), sy = y < yEnd ? 1 : -1;
			int err = dx + dy;
			for (;;) {
				cpuReplaySolidHLine(screen, x, x, y, command.color);
				if (x == xEnd && y == yEnd) break;
				int const e2 = err * 2;
				if (e2 >= dy) { err += dy; x += sx; }
				if (e2 <= dx) { err += dx; y += sy; }
			}
			break;
		}
		case CpuCommandRectFill:
			for (int y = command.y1; y <= command.y2; ++y)
				cpuReplaySolidHLine(screen, command.x1, command.x2,
				                        y, command.color);
			break;
		}
	}
	_cpuCommandCount = 0;
	_cpuCommandReplay = false;
}

void Graphics::discardCpuCommands() {
	_cpuCommandCount = 0;
#if defined(FAKE08_GFX_SPRITE_BATCH)
	_spriteCommandCount = 0;
#endif
}

void Graphics::cpuCommandMemoryRead(int address, int length) {
	if (classifyMemoryRange(address, length) & GraphicsMemoryFramebuffer)
		flushCpuCommands();
}

void Graphics::cpuCommandMemoryWrite(int address, int length) {
	uint32_t const regions = classifyMemoryRange(address, length);
	uint32_t flushRegions = GraphicsMemoryFramebuffer | GraphicsMemoryMapping;
#if defined(FAKE08_GFX_SPRITE_BATCH)
	if (_spriteBatchEnabled)
		flushRegions |= GraphicsMemorySpriteSource |
		                GraphicsMemorySubmitState |
		                GraphicsMemoryRasterState;
#endif
	if (regions & flushRegions)
		flushCpuCommands();
}

void Graphics::setCpuCommandsEnabled(bool enabled) {
	if (_cpuCommandsEnabled == enabled) return;
	flushCpuCommands();
#if defined(FAKE08_GFX_SPRITE_BATCH)
	if (enabled) _spriteBatchEnabled = false;
#endif
	_cpuCommandsEnabled = enabled;
}

#if defined(FAKE08_GFX_SPRITE_BATCH)
void Graphics::setSpriteBatchEnabled(bool enabled) {
	if (_spriteBatchEnabled == enabled) return;
	flushCpuCommands();
	if (enabled) _cpuCommandsEnabled = false;
	_spriteBatchEnabled = enabled;
}
#endif
#endif

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
void Graphics::n64CommandCensusMemoryRead(int address, int length) {
	uint32_t const regions = classifyMemoryRange(address, length);
	if (regions & GraphicsMemoryFramebuffer)
		censusBarrier(CensusBarrierMemoryRead);
}

void Graphics::n64CommandCensusMemoryWrite(int address, int length) {
	uint32_t const regions = classifyMemoryRange(address, length);
	if (regions & GraphicsMemoryMapping) {
		censusBarrier(CensusBarrierMapping);
	} else if (regions & GraphicsMemoryFramebuffer) {
		censusBarrier(CensusBarrierFramebufferWrite);
	} else if ((regions & GraphicsMemorySpriteSource) &&
	           g_commandCensus.pendingBlits != 0) {
		censusBarrier(CensusBarrierSourceWrite);
	}
	if (regions & GraphicsMemorySubmitState)
		censusMarkSubmitState();
	if (regions & GraphicsMemoryRasterState)
		censusMarkRasterState(CensusStateAll);
}

void Graphics::n64CommandCensusText(uint32_t bytes, uint32_t glyphs,
	uint32_t rows, uint32_t controls, uint32_t cpuTicks, bool eligible) {
	++g_commandCensus.textRuns;
	g_commandCensus.textBytes += bytes;
	g_commandCensus.textGlyphs += glyphs;
	g_commandCensus.textControls += controls;
	g_commandCensus.textRows += rows;
	g_commandCensus.textCpuTicks += cpuTicks;
	if (eligible) {
		++g_commandCensus.textEligibleRuns;
		g_commandCensus.textEligibleBytes += bytes;
	}
}

void Graphics::n64CommandCensusEndFrame() {
	censusBarrier(CensusBarrierFrame);
	++g_commandCensus.frames;
	if (g_commandCensus.midBarriersThisFrame == 0)
		++g_commandCensus.framesWithoutMidBarrier;
	g_commandCensus.midBarriersThisFrame = 0;
#if defined(FAKE08_GFX_CMD_CENSUS_DUMP_FRAMES)
	constexpr uint32_t kDumpFrames = FAKE08_GFX_CMD_CENSUS_DUMP_FRAMES;
#else
	constexpr uint32_t kDumpFrames = 128;
#endif
	static_assert(kDumpFrames > 0, "graphics census cadence must be positive");
	if (g_commandCensus.frames >= kDumpFrames) {
		censusDump();
		censusReset();
	}
}
#endif

#if defined(__N64__) && defined(FAKE08_LUA_GFX_ICACHE_PAD)
// Sweep only the blitters' VR4300 I-cache color. The equal-and-opposite tail
// after copyStretchSpriteToScreen holds all subsequent functions and data at
// identical addresses, so a timing delta cannot come from moving some other
// hot subsystem. These functions are link roots but are never called.
#define FAKE08_GFX_PAD_STRING_INNER(x) #x
#define FAKE08_GFX_PAD_STRING(x) FAKE08_GFX_PAD_STRING_INNER(x)
extern "C" __attribute__((noinline, used))
void n64_lua_gfx_icache_pad() {
	__asm__ volatile(
		".space " FAKE08_GFX_PAD_STRING(FAKE08_LUA_GFX_ICACHE_PAD) "\n");
}
#endif

//start helper methods
//based on tac08 implementation of blitter()
void Graphics::copySpriteToScreen(
	uint8_t* spritebuffer,
	int scr_x,
	int scr_y,
	int spr_x,
	int spr_y,
	int spr_w,
	int spr_h,
	bool flip_x,
	bool flip_y) 
{

	//note: no clipping yet
	int scr_w = spr_w;
	int scr_h = spr_h;

	auto &drawState = _memory->drawState;
	auto &hwState = _memory->hwState;
	
	const uint8_t writeMask = hwState.colorBitmask & 15;
	const uint8_t readMask = hwState.colorBitmask >> 4;

	scr_x -= drawState.camera_x;
	scr_y -= drawState.camera_y;

	// left clip
	if (scr_x < drawState.clip_xb) {
		int nclip = drawState.clip_xb - scr_x;
		scr_x = drawState.clip_xb;
		scr_w -= nclip;
		if (!flip_x) {
			spr_x += nclip;
		} else {
			spr_w -= nclip;
		}
	}

	// right clip
	if (scr_x + scr_w > drawState.clip_xe) {
		int nclip = (scr_x + scr_w) - drawState.clip_xe;
		scr_w -= nclip;
	}

	// top clip
	if (scr_y < drawState.clip_yb) {
		int nclip = drawState.clip_yb - scr_y;
		scr_y = drawState.clip_yb;
		scr_h -= nclip;
		if (!flip_y) {
			spr_y += nclip;
		} else {
			spr_h -= nclip;
		}
	}

	// bottom clip
	if (scr_y + scr_h > drawState.clip_ye) {
		int nclip = (scr_y + scr_h) - drawState.clip_ye;
		scr_h -= nclip;
	}
	if (scr_w <= 0 || scr_h <= 0) {
		return;
	}

	// The sheet-bounds test used to run per pixel; the valid region is a
	// contiguous range in each axis, so clamp once up front instead.
	int x0 = 0, x1 = scr_w;
	if (!flip_x) {
		if (spr_x < 0) x0 = -spr_x;
		if (spr_x + x1 > 128) x1 = 128 - spr_x;
	} else {
		const int sxbase = spr_x + spr_w - 1;
		if (sxbase > 127) x0 = sxbase - 127;
		if (sxbase + 1 < x1) x1 = sxbase + 1;
	}
	int y0 = 0, y1 = scr_h;
	if (!flip_y) {
		if (spr_y < 0) y0 = -spr_y;
		if (spr_y + y1 > 128) y1 = 128 - spr_y;
	} else {
		const int sybase = spr_y + spr_h - 1;
		if (sybase > 127) y0 = sybase - 127;
		if (sybase + 1 < y1) y1 = sybase + 1;
	}
	if (x0 >= x1 || y0 >= y1) {
		return;
	}

	// Most carts retain PICO-8's identity palette, color-zero transparency,
	// and full color bitmask. Recognize that compactly after clipping so the
	// byte loop can avoid four dependent palette loads per pair without
	// keeping a large derived table in the N64's 8 KiB D-cache.
	static const uint8_t defaultDrawPalette[16] = {
		0x10, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
	};
	const bool defaultBlit = writeMask == 15 && readMask == 15 &&
		memcmp(drawState.drawPaletteMap, defaultDrawPalette, 16) == 0;

	// General palette and transparency tables are only needed off the common
	// path. The inner loops still handle a whole screen byte per write.
	uint8_t mapped[16];
	uint8_t omask[16];
	if (!defaultBlit) {
		for (int c = 0; c < 16; c++) {
			const uint8_t m = drawState.drawPaletteMap[c];
			mapped[c] = m & 0x0f;
			omask[c] = (m >> 4) ? 0x00 : 0x0f;
		}
	}

	const uint8_t wmB = writeMask * 0x11;
	const uint8_t rmB = readMask * 0x11;

	//sprite pixel for dest pixel dx: no flip s = dx + off, flipped s = fbase - dx
	const int off = spr_x - scr_x;
	const int fbase = spr_x + spr_w - 1 + scr_x;
	const int dxStart = scr_x + x0;
	const int dxEnd = scr_x + x1;

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	uint8_t *const censusFramebuffer = GetP8FrameBufferRaw();
	uintptr_t const sourceBegin = (uintptr_t)spritebuffer;
	uintptr_t const sourceEnd = sourceBegin + 0x2000;
	uintptr_t const destBegin = (uintptr_t)censusFramebuffer;
	uintptr_t const destEnd = destBegin + 0x2000;
	bool const sourceAliasesDestination =
		sourceBegin < destEnd && sourceEnd > destBegin;
	censusCommand(CensusBlit, !sourceAliasesDestination,
	              (uint32_t)(x1 - x0) * (uint32_t)(y1 - y0),
	              dxStart, scr_y + y0, dxEnd - 1, scr_y + y1 - 1);
#endif

#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
	if (defaultBlit && _memory->hwState.screenDataMemMapping == 0x60 &&
	    _memory->hwState.spriteSheetMemMapping == 0) {
		const int sourceX = flip_x
			? spr_x + spr_w - 1 - x0
			: spr_x + x0;
		const int sourceY = flip_y
			? spr_y + spr_h - 1 - y0
			: spr_y + y0;
		n64_graphics_rsp_blit_sprite(spritebuffer, GetP8FrameBufferRaw(),
		                             sourceX, sourceY,
		                             dxStart, scr_y + y0,
		                             x1 - x0, y1 - y0, flip_x, flip_y);
		return;
	}
#endif

	uint8_t *screenBuffer = GetP8FrameBuffer();

	for (int y = y0; y < y1; y++) {
		const int sy = flip_y ? (spr_y + spr_h - 1 - y) : (spr_y + y);
		const uint8_t* srow = spritebuffer + (sy << 6);
		uint8_t* drow = screenBuffer + ((scr_y + y) << 6);

		auto plotOne = [&](int dx) {
			const int s = flip_x ? (fbase - dx) : (dx + off);
			const uint8_t c = (srow[s >> 1] >> ((s & 1) << 2)) & 0x0f;
			if (defaultBlit) {
				if (!c) return;
				uint8_t* p = drow + (dx >> 1);
				if (dx & 1) {
					*p = (*p & 0x0f) | (c << 4);
				} else {
					*p = (*p & 0xf0) | c;
				}
				return;
			}
			if (!omask[c]) {
				return;
			}
			const uint8_t col = mapped[c] & writeMask & readMask;
			uint8_t* p = drow + (dx >> 1);
			if (dx & 1) {
				*p = (*p & 0x0f) | ((((*p >> 4) & ~writeMask) | col) << 4);
			} else {
				*p = (*p & 0xf0) | ((*p & 0x0f & ~writeMask) | col);
			}
		};

		// low nibble of a byte-path pixel pair is the even (lower) dest pixel
		auto blendByte = [&](uint8_t pair, uint8_t* dp) {
			if (defaultBlit) {
				const uint8_t present =
					(pair & 0x0f ? 0x0f : 0) | (pair & 0xf0 ? 0xf0 : 0);
				if (present == 0xff) {
					*dp = pair;
				} else if (present) {
					*dp = (*dp & ~present) | pair;
				}
				return;
			}
			const uint8_t lo = pair & 0x0f;
			const uint8_t hi = pair >> 4;
			const uint8_t opq = omask[lo] | (omask[hi] << 4);
			if (!opq) {
				return;
			}
			const uint8_t m = opq & wmB;
			const uint8_t col = mapped[lo] | (mapped[hi] << 4);
			if ((m & rmB) == 0xff) {
				*dp = col;
			} else {
				*dp = (*dp & ~m) | (col & m & rmB);
			}
		};

		int dx = dxStart;
		if (dx & 1) {
			plotOne(dx);
			++dx;
		}
		const int n = (dxEnd - dx) >> 1;
		if (n > 0) {
			uint8_t* dp = drow + (dx >> 1);
			if (!flip_x && !((dx + off) & 1)) {
				//aligned: one sprite byte per dest byte
				const uint8_t* sp = srow + ((dx + off) >> 1);
				for (int i = 0; i < n; i++) {
					blendByte(sp[i], dp + i);
				}
			} else if (flip_x && ((fbase - dx) & 1)) {
				//mirror-aligned: descending sprite bytes, nibbles swapped
				const uint8_t* sp = srow + ((fbase - dx) >> 1);
				for (int i = 0; i < n; i++) {
					const uint8_t p = sp[-i];
					blendByte((uint8_t)((p >> 4) | (p << 4)), dp + i);
				}
			} else {
				//phase-shifted: each dest byte straddles two sprite bytes
				for (int i = 0; i < n; i++) {
					const int d = dx + i * 2;
					const int s0 = flip_x ? (fbase - d) : (d + off);
					const int s1 = flip_x ? (s0 - 1) : (s0 + 1);
					const uint8_t c0 = (srow[s0 >> 1] >> ((s0 & 1) << 2)) & 0x0f;
					const uint8_t c1 = (srow[s1 >> 1] >> ((s1 & 1) << 2)) & 0x0f;
					blendByte((uint8_t)(c0 | (c1 << 4)), dp + i);
				}
			}
			dx += n * 2;
		}
		if (dx < dxEnd) {
			plotOne(dx);
		}
	}
}

//based on tac08 implementation of stretch_blitter()
//uses ints so we can shift bits and do integer division instead of floating point
void Graphics::copyStretchSpriteToScreen(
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
	bool flip_y)
{
	if (scr_w == 0 || scr_h == 0)
		return;

	if (spr_h == scr_h && spr_w == scr_w && !flip_x) {
		// use faster non stretch blitter if sprite is not stretched 
		//(or flipped horizontally - but skipping for that is just a hacky fix)
		copySpriteToScreen(spritebuffer, scr_x, scr_y, spr_x, spr_y, scr_w, scr_h, flip_x, flip_y);
		return;
	}

	auto &drawState = _memory->drawState;
	auto &hwState = _memory->hwState;
	uint8_t *screenBuffer = GetP8FrameBuffer();

	const uint8_t writeMask = hwState.colorBitmask & 15;
	const uint8_t readMask = hwState.colorBitmask >> 4;

	scr_x -= drawState.camera_x;
	scr_y -= drawState.camera_y;

	if (scr_w < 0){
		flip_x = !flip_x;
		scr_w = -scr_w;
		scr_x -= scr_w;
	}
	if (scr_h < 0) {
		flip_y = !flip_y;
		scr_h = -scr_h;
		scr_y -= scr_h;
	}

	//shift bits to avoid floating point math
	spr_x = spr_x << 16;
	spr_y = spr_y << 16;
	spr_w = spr_w << 16;
	spr_h = spr_h << 16;

	int dx = spr_w / scr_w;
	int dy = spr_h / scr_h;

	// left clip
	if (scr_x < drawState.clip_xb) {
		int nclip = drawState.clip_xb - scr_x;
		scr_x = drawState.clip_xb;
		scr_w -= nclip;
		if (!flip_x) {
			spr_x += nclip * dx;
		} else {
			spr_w -= nclip * dx;
		}
	}

	// right clip
	if (scr_x + scr_w > drawState.clip_xe) {
		int nclip = (scr_x + scr_w) - drawState.clip_xe;
		scr_w -= nclip;
	}

	// top clip
	if (scr_y < drawState.clip_yb) {
		int nclip = drawState.clip_yb - scr_y;
		scr_y = drawState.clip_yb;
		scr_h -= nclip;
		if (!flip_y) {
			spr_y += nclip * dy;
		} else {
			spr_h -= nclip * dy;
		}
	}

	// bottom clip
	if (scr_y + scr_h > drawState.clip_ye) {
		int nclip = (scr_y + scr_h) - drawState.clip_ye;
		scr_h -= nclip;
	}

	if (flip_y) {
		spr_y += spr_h - 1 * dy;
		dy = -dy;
	}

	if (scr_w <= 0 || scr_h <= 0) {
		return;
	}

	// Same byte-wise structure as copySpriteToScreen: per-call palette and
	// opacity tables, two pixels per screen write. The source index is
	// re-derived per pixel because fractional stepping makes source runs
	// non-contiguous; out-of-sheet source pixels blend as transparent
	// (the old code also skipped them, but read out of bounds when the
	// index went negative).
	uint8_t mapped[16];
	uint8_t omask[16];
	for (int c = 0; c < 16; c++) {
		const uint8_t m = drawState.drawPaletteMap[c];
		mapped[c] = m & 0x0f;
		omask[c] = (m >> 4) ? 0x00 : 0x0f;
	}
	const uint8_t wmB = writeMask * 0x11;
	const uint8_t rmB = readMask * 0x11;

	//fixed-point source x for dest column x is sx0 + x * sdx
	const int sx0 = flip_x ? (spr_x + spr_w - dx) : spr_x;
	const int sdx = flip_x ? -dx : dx;

	for (int y = 0; y < scr_h; y++) {
		const int sprY = (spr_y + y * dy) >> 16;
		if (sprY < 0 || sprY > 127) {
			continue;
		}
		const uint8_t* srow = spritebuffer + (sprY << 6);
		uint8_t* drow = screenBuffer + ((scr_y + y) << 6);

		auto srcPix = [&](int x, uint8_t &c) -> bool {
			const int s = (sx0 + x * sdx) >> 16;
			if (s < 0 || s > 127) {
				return false;
			}
			c = (srow[s >> 1] >> ((s & 1) << 2)) & 0x0f;
			return true;
		};

		auto plotOne = [&](int dxAbs) {
			uint8_t c;
			if (!srcPix(dxAbs - scr_x, c) || !omask[c]) {
				return;
			}
			const uint8_t col = mapped[c] & writeMask & readMask;
			uint8_t* p = drow + (dxAbs >> 1);
			if (dxAbs & 1) {
				*p = (*p & 0x0f) | ((((*p >> 4) & ~writeMask) | col) << 4);
			} else {
				*p = (*p & 0xf0) | ((*p & 0x0f & ~writeMask) | col);
			}
		};

		int dxp = scr_x;
		const int dxEnd = scr_x + scr_w;
		if (dxp & 1) {
			plotOne(dxp);
			++dxp;
		}
		const int nb = (dxEnd - dxp) >> 1;
		if (nb > 0) {
			uint8_t* dp = drow + (dxp >> 1);
			for (int i = 0; i < nb; i++) {
				const int x = dxp - scr_x + i * 2;
				uint8_t c0 = 0, c1 = 0;
				const uint8_t o0 = srcPix(x, c0) ? omask[c0] : 0;
				const uint8_t o1 = srcPix(x + 1, c1) ? omask[c1] : 0;
				const uint8_t opq = o0 | (o1 << 4);
				if (!opq) {
					continue;
				}
				const uint8_t m = opq & wmB;
				const uint8_t col = mapped[c0] | (mapped[c1] << 4);
				if ((m & rmB) == 0xff) {
					dp[i] = col;
				} else {
					dp[i] = (dp[i] & ~m) | (col & m & rmB);
				}
			}
			dxp += nb * 2;
		}
		if (dxp < dxEnd) {
			plotOne(dxp);
		}
	}
}

#if defined(__N64__) && defined(FAKE08_LUA_GFX_ICACHE_PAD)
extern "C" __attribute__((noinline, used))
void n64_lua_gfx_icache_tail() {
	__asm__ volatile(
		// The two noinline spacer functions contribute 32 bytes of prologue/
		// return code in total. Reserve 16 KiB including that code so every
		// downstream symbol keeps its original direct-mapped cache color.
		".space (16352 - "
		FAKE08_GFX_PAD_STRING(FAKE08_LUA_GFX_ICACHE_PAD) ")\n");
}
#undef FAKE08_GFX_PAD_STRING
#undef FAKE08_GFX_PAD_STRING_INNER
#endif

void Graphics::swap(int *x, int *y) {
	int temp;
	temp = *x;
	*x = *y;
	*y = temp;
}

void Graphics::applyCameraToPoint(int *x, int *y) {
	*x -= _memory->drawState.camera_x;
	*y -= _memory->drawState.camera_y;
}

void Graphics::sortPointsLtoR(int *x1, int *y1, int *x2, int *y2){
	if (*x1 > *x2) {
		swap(x1, x2);
		swap(y1, y2);
	}
}

void Graphics::sortCoordsForRect(int *x1, int *y1, int *x2, int *y2){
	if (*x1 > *x2) {
		swap(x1, x2);
	}

	if (*y1 > *y2) {
		swap(y1, y2);
	}
}

bool Graphics::isOnScreen(int x, int y) {
	return 
		x >= 0 && 
		x <= 127 && 
		y >= 0 && 
		y <= 127;
}

bool Graphics::isColorTransparent(uint8_t color) {
	color = color & 0x0f;
	return (_memory->drawState.drawPaletteMap[color] >> 4) > 0; //upper bits indicate transparency
}

uint8_t Graphics::getDrawPalMappedColor(uint8_t color) {
	color = color & 0x0f;
	return _memory->drawState.drawPaletteMap[color] & 0x0f; //bits 0-3 are color
}

uint8_t Graphics::getScreenPalMappedColor(uint8_t color) {
	color = color & 0x0f;
	return _memory->drawState.screenPaletteMap[color] & 0x8f;
}

bool Graphics::isWithinClip(int x, int y) {
	return 
		x >= _memory->drawState.clip_xb && 
		x < _memory->drawState.clip_xe && 
		y >= _memory->drawState.clip_yb && 
		y < _memory->drawState.clip_ye;
}

bool Graphics::isXWithinClip(int x) {
	return 
		x >= _memory->drawState.clip_xb && 
		x < _memory->drawState.clip_xe;
}

bool Graphics::isYWithinClip(int y) {
	return 
		y >= _memory->drawState.clip_yb && 
		y < _memory->drawState.clip_ye;
}

int clampCoordToScreenDims(int val) {
	return clamp(val, 0, 128);
}

int Graphics::clampXCoordToClip(int x) {
	return clamp(
		x,
		(int)_memory->drawState.clip_xb,
		(int)_memory->drawState.clip_xe - 1);
}

int Graphics::clampYCoordToClip(int y) {
	return clamp(
		y,
		(int)_memory->drawState.clip_yb,
		(int)_memory->drawState.clip_ye - 1);
}


void Graphics::_safeSetPixelFromPen(int x, int y) {
	if (isWithinClip(x, y)){
#if defined(FAKE08_GFX_CPU_CMDS)
		if (cpuQueueSolid(CpuCommandPset, x, y, x, y)) return;
#endif
		_setPixelFromPen(x, y);
	}
}

void Graphics::_setPixelFromSprite(int x, int y, uint8_t col) {
	x = x & 127;
	y = y & 127;

	auto &drawState = _memory->drawState;
	auto &hwState = _memory->hwState;
	uint8_t *screenBuffer = GetP8FrameBuffer();

	//col = getDrawPalMappedColor(col);
	col = drawState.drawPaletteMap[col & 0x0f] & 0x0f; 

	if (hwState.colorBitmask != 0xff) {
		//from pico 8 wiki:
		//dst_color = (dst_color & ~write_mask) | (src_color & write_mask & read_mask)
		uint8_t writeMask = hwState.colorBitmask & 15;
		uint8_t readMask = hwState.colorBitmask >> 4;
		//uint8_t source = pget(x, y);
		uint8_t source = (BITMASK(0) & x) == 0 
				? screenBuffer[COMBINED_IDX(x, y)] & 0x0f //just first 4 bits
				: screenBuffer[COMBINED_IDX(x, y)] >> 4;
		col = (source & ~writeMask) | (col & writeMask & readMask);
	}

	setPixelNibble(x, y, col, screenBuffer);
}

void Graphics::_setPixelFromPen(int x, int y) {
	x = x & 127;
	y = y & 127;

	auto &drawState = _memory->drawState;
	auto &hwState = _memory->hwState;
	uint8_t *screenBuffer = GetP8FrameBuffer();

	uint8_t col = drawState.color;

	uint8_t col0 = col & 0x0f;
	uint8_t col1 = (col & 0xf0) >> 4;

	uint8_t finalC = col0;


	//uint8_t gridX = x % 4;
	//uint8_t gridY = y % 4;
	//uint8_t bitPlace = gridY * 4 + gridX;
	uint8_t bitPlace = 15 - ((x & 3) + 4 * (y & 3));

	uint16_t fillp = ((uint16_t)drawState.fillPattern[1] << 8) + drawState.fillPattern[0];
	bool altColor = (fillp >> bitPlace) & 0x1;
	if (altColor) {
		if (drawState.fillPatternTransparencyBit & 1){
			return;
		}

		finalC = col1;
	}

	//finalC = getDrawPalMappedColor(finalC);
	finalC = drawState.drawPaletteMap[finalC & 0x0f] & 0x0f;

	//from pico 8 wiki:
	//dst_color = (dst_color & ~write_mask) | (src_color & write_mask & read_mask)
	if (hwState.colorBitmask != 0xff){
		uint8_t writeMask = hwState.colorBitmask & 15;
		uint8_t readMask = hwState.colorBitmask >> 4;

		//camera should already be applied, and x and y should be safe coords by now, so don't use pget
		//uint8_t source = pget(x, y);
		uint8_t source = (BITMASK(0) & x) == 0 
			? screenBuffer[COMBINED_IDX(x, y)] & 0x0f //just first 4 bits
			: screenBuffer[COMBINED_IDX(x, y)] >> 4;

		finalC = (source & ~writeMask) | (finalC & writeMask & readMask);
	}

	setPixelNibble(x, y, finalC, screenBuffer);
}

void Graphics::cls() {
	this->cls(0);
}

void Graphics::cls(uint8_t color) {
	color = color & 15;

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusCommand(CensusCls, true, 128u * 128u, 0, 0, 127, 127);
#endif

#if defined(FAKE08_GFX_CPU_CMDS)
	bool const cpuQueued = _cpuCommandsEnabled && !_cpuCommandReplay;
	if (cpuQueued) cpuQueueCls(color);
#else
	constexpr bool cpuQueued = false;
#endif

#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
	if (!cpuQueued && _memory->hwState.screenDataMemMapping == 0x60) {
		n64_graphics_rsp_fill_rect(GetP8FrameBufferRaw(), 0, 0, 127, 127,
		                           color);
	} else
#endif
	{
		if (!cpuQueued) {
			uint8_t val = color << 4 | color;
			memset(GetP8FrameBuffer(), val, sizeof(_memory->screenBuffer));
		}
	}

	_memory->drawState.text_x = 0;
	_memory->drawState.text_y = 0;

	_memory->drawState.clip_xb = 0;
	_memory->drawState.clip_yb = 0;
	_memory->drawState.clip_xe = 128;
	_memory->drawState.clip_ye = 128;
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusMarkSubmitState();
#endif
}

void Graphics::pset(int x, int y){
	this->pset(x, y, _memory->drawState.color);
}

void Graphics::pset(int x, int y, uint8_t col){
	color(col);

	applyCameraToPoint(&x, &y);

	if (isWithinClip(x, y)){
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
		censusCommand(CensusPset, true, 1, x, y, x, y);
#endif
#if defined(FAKE08_GFX_CPU_CMDS)
		if (cpuQueueSolid(CpuCommandPset, x, y, x, y)) return;
#endif
		_setPixelFromPen(x, y);
	}
}

uint8_t Graphics::pget(int x, int y){
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusBarrier(CensusBarrierPget);
#endif
	applyCameraToPoint(&x, &y);

	if (isOnScreen(x, y)){
		return getPixelNibble(x, y, GetP8FrameBuffer());
	}

	return 0;
}

uint8_t Graphics::color(){
	return color(6);
}

uint8_t Graphics::color(uint8_t col){
	uint8_t prev = _memory->drawState.color;

	_memory->drawState.color = col;

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	if (prev != col) censusMarkRasterState(CensusStateFill);
#endif

	return prev;
}

void Graphics::line () {
	//just invalidate line state
	_memory->drawState.line_x = 0;
	_memory->drawState.line_y = 0;
	_memory->drawState.lineInvalid = 1;
}

void Graphics::line (uint8_t col){
	color(col);

	this->line();
}

void Graphics::line (int x1, int y1){
	if (this->_memory->drawState.lineInvalid == false){
		this->line(_memory->drawState.line_x, _memory->drawState.line_y, x1, y1, _memory->drawState.color);
	}
}

void Graphics::line (int x1, int y1, uint8_t col){
	if (_memory->drawState.lineInvalid == false){
		this->line(_memory->drawState.line_x, _memory->drawState.line_y, x1, y1, col);
	}
}

void Graphics::line (int x1, int y1, int x2, int y2){
	this->line(x1, y1, x2, y2, _memory->drawState.color);
}

void Graphics::_private_h_line(int x1, int x2, int y){
	auto &drawState = _memory->drawState;
	auto &hwState = _memory->hwState;

	if (!(y >= drawState.clip_yb && y < drawState.clip_ye)) {
		return;
	}

	if ((x1 < drawState.clip_xb && x2 < drawState.clip_xb) ||
		(x1 >= drawState.clip_xe && x2 >= drawState.clip_xe)) {
			return;
	}

	int maxx = clamp(
		std::max(x1, x2),
		(int)drawState.clip_xb,
		(int)drawState.clip_xe - 1);

	int minx = clamp(
		std::min(x1, x2),
		(int)drawState.clip_xb,
		(int)drawState.clip_xe - 1);

#if defined(FAKE08_GFX_CPU_CMDS)
	if (cpuQueueSolid(CpuCommandHLine, minx, y, maxx, y)) return;
#endif

	bool canmemset = hwState.colorBitmask == 0xff && 
		drawState.fillPattern[0] == 0 && 
		drawState.fillPattern[1] == 0 &&
		maxx - minx > 1;

	if (canmemset) {
		uint8_t color = getDrawPalMappedColor(drawState.color);
#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
		if (_memory->hwState.screenDataMemMapping == 0x60) {
			n64_graphics_rsp_fill_rect(GetP8FrameBufferRaw(), minx, y,
			                           maxx, y, color);
			return;
		}
#endif
		uint8_t * screenBuffer = GetP8FrameBuffer();
		//zepto 8 adapted otimized line draw with memset
		uint8_t *p = screenBuffer + (y*64);

        if (minx & 1)
        {
			
            p[minx / 2] = (p[minx / 2] & 0x0f) | (color << 4);
            ++minx;
        }

        if ((maxx & 1) == 0)
        {
			
            p[maxx / 2] = (p[maxx / 2] & 0xf0) | color;
            --maxx;
        }

        memset(p + minx / 2, color * 0x11, (maxx - minx + 1) / 2);
	}
	else {
		for (int x = minx; x <= maxx; x++){
			_setPixelFromPen(x, y);
		}
	}
}

void Graphics::_private_v_line (int y1, int y2, int x){
	auto &drawState = _memory->drawState;
	auto &hwState = _memory->hwState;

	if (!(x >= drawState.clip_xb && x < drawState.clip_xe)) {
		return;
	}

	if ((y1 < drawState.clip_yb && y2 < drawState.clip_yb) ||
		(y1 >= drawState.clip_ye && y2 >= drawState.clip_ye)) {
			return;
	}

	int maxy = clamp(
		std::max(y1, y2),
		(int)drawState.clip_yb,
		(int)drawState.clip_ye - 1);

	int miny = clamp(
		std::min(y1, y2),
		(int)drawState.clip_yb,
		(int)drawState.clip_ye - 1);

#if defined(FAKE08_GFX_CPU_CMDS)
	if (cpuQueueSolid(CpuCommandVLine, x, miny, x, maxy)) return;
#endif

	uint8_t * screenBuffer = GetP8FrameBuffer();

	bool skipPen = hwState.colorBitmask == 0xff && 
		drawState.fillPattern[0] == 0 && 
		drawState.fillPattern[1] == 0;

	if (skipPen) {
		uint8_t color = getDrawPalMappedColor(drawState.color);
		uint8_t mask = (x & 1) ? 0x0f : 0xf0;
		uint8_t nibble = (x & 1) ? color << 4 : color;

		for (int16_t y = miny; y <= maxy; ++y)
        {
			int pixIdx = COMBINED_IDX(x, y);
            auto &data = screenBuffer[pixIdx];
            data = (data & mask) | nibble;
        }
	}
	else {
		for (int y = miny; y <= maxy; y++){
			_setPixelFromPen(x, y);
		}
	}
}

void Graphics::line(int x0, int y0, int x1, int y1, uint8_t col) {
	_memory->drawState.line_x = x1;
	_memory->drawState.line_y = y1;
	_memory->drawState.lineInvalid = 0;

	applyCameraToPoint(&x0, &y0);
	applyCameraToPoint(&x1, &y1);

	color(col);

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	CensusOp const censusOp = x0 == x1 ? CensusVLine
	                        : y0 == y1 ? CensusHLine : CensusDLine;
	int const censusMinX = max(min(x0, x1), (int)_memory->drawState.clip_xb);
	int const censusMaxX = min(max(x0, x1), (int)_memory->drawState.clip_xe - 1);
	int const censusMinY = max(min(y0, y1), (int)_memory->drawState.clip_yb);
	int const censusMaxY = min(max(y0, y1), (int)_memory->drawState.clip_ye - 1);
	if (censusMinX <= censusMaxX && censusMinY <= censusMaxY) {
		uint32_t const pixels = (uint32_t)max(abs(x1 - x0), abs(y1 - y0)) + 1;
		censusCommand(censusOp, true, pixels,
		              censusMinX, censusMinY, censusMaxX, censusMaxY);
	}
#endif

#if defined(FAKE08_GFX_CPU_CMDS)
	if (x0 != x1 && y0 != y1 &&
	    isWithinClip(x0, y0) && isWithinClip(x1, y1) &&
	    cpuQueueSolid(CpuCommandLine, x0, y0, x1, y1))
		return;
#endif

	//vertical line
	if (x0 == x1) {
		_private_v_line(y0, y1, x0);
	} 
	else if (y0 == y1) {
		_private_h_line(x0, x1, y0);
	}
	else {
		//tac08 line impl for diagonals (this should work for horizontal and vertical as well,
		//but it has more branching)
		int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
		int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
		int err = dx + dy, e2; /* error value e_xy */

		if (g_lineDirectFastMode == 1 &&
		    _memory->hwState.colorBitmask == 0xff) {
			auto &drawState = _memory->drawState;
			uint8_t *const screen = GetP8FrameBuffer();
			uint16_t const pattern = (uint16_t)drawState.fillPattern[0] |
			                         ((uint16_t)drawState.fillPattern[1] << 8);
			uint8_t const primary = getDrawPalMappedColor(drawState.color);
			uint8_t const alternate =
				getDrawPalMappedColor(drawState.color >> 4);
			bool const transparent =
				(drawState.fillPatternTransparencyBit & 1) != 0;

			for (;;) {
				if (x0 >= drawState.clip_xb && x0 < drawState.clip_xe &&
				    y0 >= drawState.clip_yb && y0 < drawState.clip_ye) {
					int const bit = 15 - ((x0 & 3) + 4 * (y0 & 3));
					bool const alt = ((pattern >> bit) & 1) != 0;
					if (!(alt && transparent)) {
						uint8_t const c = alt ? alternate : primary;
						uint8_t &pixel = screen[(y0 << 6) | (x0 >> 1)];
						pixel = (x0 & 1)
							? (uint8_t)((pixel & 0x0f) | (c << 4))
							: (uint8_t)((pixel & 0xf0) | c);
					}
				}
				if (x0 == x1 && y0 == y1)
					break;
				e2 = 2 * err;
				if (e2 >= dy) { err += dy; x0 += sx; }
				if (e2 <= dx) { err += dx; y0 += sy; }
			}
			return;
		}

		for (;;) { /* loop */
			_safeSetPixelFromPen(x0, y0);
			if (x0 == x1 && y0 == y1)
				break;
			e2 = 2 * err;
			if (e2 >= dy) {
				err += dy;
				x0 += sx;
			} /* e_xy+e_x > 0 */
			if (e2 <= dx) {
				err += dx;
				y0 += sy;
			} /* e_xy+e_y < 0 */
		}
	}
}


void Graphics::tline(int x0, int y0, int x1, int y1, fix32 mx, fix32 my){
	tline(
		x0,
		y0,
		x1,
		y1,
		mx,
		my,
		fix32::frombits(0x2000), // 1/8
		fix32(0)
	);
}

fix32 getTlineMask(uint8_t dim){
	if (dim == 0) {
		return fix32::frombits(0xffffff);
	}

	return fix32(dim) - fix32::frombits(1);
}

//ported from zepto 8 impl
void Graphics::tline(int x0, int y0, int x1, int y1, fix32 mx, fix32 my, fix32 mdx, fix32 mdy){
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackTline,
	                  censusClampPixels(max(
	                      censusMagnitude((int64_t)x1 - x0),
	                      censusMagnitude((int64_t)y1 - y0)) + 1));
#endif
	applyCameraToPoint(&x0, &y0);
	applyCameraToPoint(&x1, &y1);

	//determine whether x or y coordinates need to get incremented
	bool xDifGreater = std::abs(x1 - x0) >= std::abs(y1 - y0);
	int dx = xDifGreater ? x0 <= x1 ? 1 : -1 : 0;
    int dy = xDifGreater ? 0 : y0 <= y1 ? 1 : -1;

	bool vertical = x0 == x1;

	int x = clampXCoordToClip(x0);
	int xend = clampXCoordToClip(x1);
	int y = clampYCoordToClip(y0);
	int yend = clampYCoordToClip(y1);

	auto &ds = _memory->drawState;

	// Retrieve masks for wrap-around and subtract 0x0.0001
	fix32 xmask = getTlineMask(ds.tlineMapWidth);
	fix32 ymask = getTlineMask(ds.tlineMapHeight);

	// Advance texture coordinates; do it in steps to avoid overflows
    int delta = abs(xDifGreater ? x - x0 : y - y0);
    while (delta) {
        int step = std::min(8192, delta);
        mx = (mx & ~xmask) | ((mx + mdx * fix32(step)) & xmask);
        my = (my & ~ymask) | ((my + mdy * fix32(step)) & ymask);
        delta -= step;
    }

	for (;;) {
        // Find sprite in map memory
        int sx = (ds.tlineMapXOffset + int(mx & xmask));
        int sy = (ds.tlineMapYOffset + int(my & ymask));
		uint8_t sprite = mget(sx, sy);
        //uint8_t bits = fget(sprite);

		int spr_x = (sprite % 16) * 8;
		int spr_y = (sprite / 16) * 8;

        // If found, draw pixel //todo layer param
		//if (cell && ((layer == 0) || (fget(cell) & layer))) {
        if (sprite) {
            //uint8_t col = _memory->spriteSheetData.gfx.get(spr_x + (int(mx << 3) & 0x7),
            //                        spr_y + (int(my << 3) & 0x7));
			uint8_t col = getPixelNibble(
				spr_x + (int(mx << 3) & 0x7),
				spr_y + (int(my << 3) & 0x7),
				_memory->spriteSheetData);

            if (!isColorTransparent(col) && isWithinClip(x, y)) {
                _setPixelFromSprite(x, y, col);
            }
        }

        // Advance source coordinates
        mx = (mx & ~xmask) | ((mx + mdx) & xmask);
        my = (my & ~ymask) | ((my + mdy) & ymask);

        // Advance destination coordinates
        if (xDifGreater) {
            if (x == xend)
                break;
            x += dx;
            y = y0 + ((float)(x - x0) / (x1 - x0)) * (y1 - y0);
        }
        else {
            if (y == yend)
                break;
            y += dy;
			if (! vertical) {
            	x = x0 + ((float)(y - y0) / (y1 - y0)) * (x1 - x0);
			}
		}
	}
}

void Graphics::circ(int ox, int oy){
	this->circ(ox, oy, 4);
}

void Graphics::circ(int ox, int oy, int r){
	this->circ(ox, oy, r, _memory->drawState.color);
}

void Graphics::circ(int ox, int oy, int r, uint8_t col){
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackShape,
	                  r < 0 ? 0 : censusClampPixels(8ull * ((uint64_t)r + 1)));
#endif
	color(col);

	applyCameraToPoint(&ox, &oy);

	int x = r;
	int y = 0;
	int decisionOver2 = 1-x;

	while (y <= x) {
		_safeSetPixelFromPen(ox + x, oy + y);
		_safeSetPixelFromPen(ox + y, oy + x);
		_safeSetPixelFromPen(ox - x, oy + y);
		_safeSetPixelFromPen(ox - y, oy + x);

		_safeSetPixelFromPen(ox - x, oy - y);
		_safeSetPixelFromPen(ox - y, oy - x);
		_safeSetPixelFromPen(ox + x, oy - y);
		_safeSetPixelFromPen(ox + y, oy - x);

		y += 1;
		if (decisionOver2 < 0) {
			decisionOver2=decisionOver2+2*y+1;
		}
		else {
			x = x-1;
			decisionOver2 = decisionOver2 + 2 * (y - x) + 1;
		}
	}

}

void Graphics::circfill(int ox, int oy){
	this->circfill(ox, oy, 4);
}

void Graphics::circfill(int ox, int oy, int r){
	this->circfill(ox, oy, r, _memory->drawState.color);
}

void Graphics::_invertedCircfill(int ox, int oy, int r, uint8_t col){
	color(col);

	applyCameraToPoint(&ox, &oy);

	int clipLeft = _memory->drawState.clip_xb;
	int clipRight = _memory->drawState.clip_xe;
	int clipTop = _memory->drawState.clip_yb;
	int clipBottom = _memory->drawState.clip_ye;

	int circleTop = oy - r;
	int circleBottom = oy + r;

	// Fill rows above the circle
	for (int row = clipTop; row < circleTop && row < clipBottom; row++) {
		_private_h_line(clipLeft, clipRight - 1, row);
	}

	// Fill rows that intersect the circle (left and right of circle)
	if (r >= 0) {
		int x = -r, y = 0, err = 2 - 2 * r;
		int lastY = -1;
		do {
			// For each y offset, draw lines outside the circle
			if (oy + y != lastY) {
				// Right side of screen (to the right of circle)
				if (ox + x + 1 < clipRight) {
					_private_h_line(ox - x + 1, clipRight - 1, oy + y);
				}
				// Left side of screen (to the left of circle)
				if (ox + x - 1 >= clipLeft) {
					_private_h_line(clipLeft, ox + x - 1, oy + y);
				}
			}
			if (y > 0 && oy - y != lastY) {
				// Right side of screen (to the right of circle)
				if (ox + x + 1 < clipRight) {
					_private_h_line(ox - x + 1, clipRight - 1, oy - y);
				}
				// Left side of screen (to the left of circle)
				if (ox + x - 1 >= clipLeft) {
					_private_h_line(clipLeft, ox + x - 1, oy - y);
				}
			}
			lastY = oy + y;
			int savedR = r;
			r = err;
			if (r > x)
				err += ++x * 2 + 1;
			if (r <= y)
				err += ++y * 2 + 1;
			r = savedR;
		} while (x < 0);
	}

	// Fill rows below the circle
	for (int row = circleBottom + 1; row < clipBottom; row++) {
		_private_h_line(clipLeft, clipRight - 1, row);
	}
}

void Graphics::circfill(int ox, int oy, int r, uint8_t col){
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	bool const censusInverted =
		(_memory->drawState.colorSettingFlag & 0x02) != 0;
	uint32_t const censusPixels = censusInverted
		? censusArea((int64_t)_memory->drawState.clip_xe -
		                 _memory->drawState.clip_xb,
		             (int64_t)_memory->drawState.clip_ye -
		                 _memory->drawState.clip_yb)
		: r < 0 ? 0 : censusClampPixels(
		      3ull * (uint64_t)r * (uint64_t)r + 1);
	censusUnsupported(CensusFallbackShape, censusPixels);
#endif
	// Check if inverted fill mode is enabled (bit 1 of colorSettingFlag at 0x5f34)
	bool invertedFill = (_memory->drawState.colorSettingFlag & 0x02) != 0;

	if (invertedFill) {
		return _invertedCircfill(ox, oy, r, col);
	}

	color(col);

	applyCameraToPoint(&ox, &oy);

	if (r == 0) {
		_safeSetPixelFromPen(ox, oy);
	}
	else if (r == 1) {
		_safeSetPixelFromPen(ox, oy - 1);
		_private_h_line(ox-1, ox+1, oy);
		_safeSetPixelFromPen(ox, oy + 1);
	}
	else if (r > 0) {
		int x = -r, y = 0, err = 2 - 2 * r;
		do {
			_private_h_line(ox - x, ox + x, oy + y);
			_private_h_line(ox - x, ox + x, oy - y);
			r = err;
			if (r > x)
				err += ++x * 2 + 1;
			if (r <= y)
				err += ++y * 2 + 1;
		} while (x < 0);
	}
}

void Graphics::oval(int x0, int y0, int x1, int y1) {
	this->oval(x0, y0, x1, y1, _memory->drawState.color);
}

//https://stackoverflow.com/a/8448181
void Graphics::oval(int x0, int y0, int x1, int y1, uint8_t col) {
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackShape,
	                  censusClampPixels(2ull * (
	                      censusMagnitude((int64_t)x1 - x0) +
	                      censusMagnitude((int64_t)y1 - y0) + 2)));
#endif
	color(col);

	applyCameraToPoint(&x0, &y0);
	applyCameraToPoint(&x1, &y1);

	sortCoordsForRect(&x0, &y0, &x1, &y1);

	//x radius and y radius
	int xr = (x1 - x0) / 2;
	int yr = (y1 - y0) / 2;

	//center location
	int xc = x0 + xr;
	int yc = y0 + yr;

	int wx, wy;
    int thresh;
    int asq = xr * xr;
    int bsq = yr * yr;
    int xa, ya;

	_safeSetPixelFromPen(xc, yc+yr);
    _safeSetPixelFromPen(xc, yc-yr);

    wx = 0;
    wy = yr;
    xa = 0;
    ya = asq * 2 * yr;
    thresh = asq / 4 - asq * yr;

    for (;;) {
        thresh += xa + bsq;

        if (thresh >= 0) {
            ya -= asq * 2;
            thresh -= ya;
            wy--;
        }

        xa += bsq * 2;
        wx++;

        if (xa >= ya) {
        	break;
		}


        _safeSetPixelFromPen(xc+wx, yc-wy);
        _safeSetPixelFromPen(xc-wx, yc-wy);
        _safeSetPixelFromPen(xc+wx, yc+wy);
        _safeSetPixelFromPen(xc-wx, yc+wy);
    }

    _safeSetPixelFromPen(xc+xr, yc);
    _safeSetPixelFromPen(xc-xr, yc);

    wx = xr;
    wy = 0;
    xa = bsq * 2 * xr;

    ya = 0;
    thresh = bsq / 4 - bsq * xr;

    for (;;) {
        thresh += ya + asq;

        if (thresh >= 0) {
            xa -= bsq * 2;
            thresh = thresh - xa;
            wx--;
        }

        ya += asq * 2;
        wy++;

        if (ya > xa) {
        	break;
		}
		if (ya == 0 && xa == 0) {
			break;
		}

        _safeSetPixelFromPen(xc+wx, yc-wy);
        _safeSetPixelFromPen(xc-wx, yc-wy);
        _safeSetPixelFromPen(xc+wx, yc+wy);
        _safeSetPixelFromPen(xc-wx, yc+wy);
    }
}

void Graphics::ovalfill(int x0, int y0, int x1, int y1) {
	this->ovalfill(x0, y0, x1, y1, _memory->drawState.color);
}

//https://stackoverflow.com/a/8448181
void Graphics::ovalfill(int x0, int y0, int x1, int y1, uint8_t col){
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackShape,
	                  censusClampPixels(
	                      (censusMagnitude((int64_t)x1 - x0) + 1) *
	                      (censusMagnitude((int64_t)y1 - y0) + 1) * 3 / 4));
#endif
	color(col);

	applyCameraToPoint(&x0, &y0);
	applyCameraToPoint(&x1, &y1);

	sortCoordsForRect(&x0, &y0, &x1, &y1);

	//x radius and y radius
	int xr = (x1 - x0) / 2;
	int yr = (y1 - y0) / 2;

	//center location
	int xc = x0 + xr;
	int yc = y0 + yr;

	int wx, wy;
    int thresh;
    int asq = xr * xr;
    int bsq = yr * yr;
    int xa, ya;

	_private_v_line(yc+yr, yc-yr, xc);

    wx = 0;
    wy = yr;
    xa = 0;
    ya = asq * 2 * yr;
    thresh = asq / 4 - asq * yr;

    for (;;) {
        thresh += xa + bsq;

        if (thresh >= 0) {
            ya -= asq * 2;
            thresh -= ya;
            wy--;
        }

        xa += bsq * 2;
        wx++;

        if (xa >= ya) {
        	break;
		}

		_private_h_line(xc+wx, xc-wx, yc-wy);
		_private_h_line(xc+wx, xc-wx, yc+wy);
    }

	_private_h_line(xc+xr, xc-xr, yc);

    wx = xr;
    wy = 0;
    xa = bsq * 2 * xr;

    ya = 0;
    thresh = bsq / 4 - bsq * xr;

    for (;;) {
        thresh += ya + asq;

        if (thresh >= 0) {
            xa -= bsq * 2;
            thresh = thresh - xa;
            wx--;
        }

        ya += asq * 2;
        wy++;

        if (ya > xa) {
        	break;
		}
		if (ya == 0 && xa == 0) {
			break;
		}

		_private_h_line(xc+wx, xc-wx, yc-wy);
		_private_h_line(xc+wx, xc-wx, yc+wy);
    }
	/*
	//this algo doesn't like up correctly
	//center line
	_private_h_line(xc - xr, xc + xr, yc, col);

	for (int y = 1; y <= yr; y++) {
		int x = currWidth - (dx - 1);  // try slopes of dx - 1 or more
		for ( ; x > 0; x--) {
			if (x*x*hh + y*y*ww <= hhww) {
				break;
			}
		}
		dx = currWidth - x;  // current approximation of the slope
		currWidth = x;

		_private_h_line(xc - currWidth, xc + currWidth, yc + y, col);
		_private_h_line(xc - currWidth, xc + currWidth, yc - y, col);
	}
	*/
}

void Graphics::rect(int x1, int y1, int x2, int y2) {
	this->rect(x1, y1, x2, y2, _memory->drawState.color);
}

void Graphics::rect(int x1, int y1, int x2, int y2, uint8_t col) {
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackShape,
	                  censusClampPixels(2ull * (
	                      censusMagnitude((int64_t)x2 - x1) +
	                      censusMagnitude((int64_t)y2 - y1) + 2)));
#endif
	_memory->drawState.color = col;

	//applyCameraToPoint(&x1, &y1);
	x1 -= _memory->drawState.camera_x;
	y1 -= _memory->drawState.camera_y;
	//applyCameraToPoint(&x2, &y2);
	x2 -= _memory->drawState.camera_x;
	y2 -= _memory->drawState.camera_y;

	int temp;

	if (x1 > x2) {
		temp = x1;
		x1 = x2;
		x2 = temp;
	}
	if (y1 > y2) {
		temp = y1;
		y1 = y2;
		y2 = temp;
	}

	_private_h_line(x1, x2, y1);
	_private_h_line(x1, x2, y2);

	_private_v_line(y1, y2, x1);
	_private_v_line(y1, y2, x2);
}

void Graphics::rectfill(int x1, int y1, int x2, int y2) {
	this->rectfill(x1, y1, x2, y2, _memory->drawState.color);
}

void Graphics::rectfill(int x1, int y1, int x2, int y2, uint8_t col) {
	auto &drawState = _memory->drawState;

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	uint8_t const previousColor = drawState.color;
#endif
	drawState.color = col;
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	if (previousColor != col) censusMarkRasterState(CensusStateFill);
#endif

	//applyCameraToPoint(&x1, &y1);
	x1 -= drawState.camera_x;
	y1 -= drawState.camera_y;
	//applyCameraToPoint(&x2, &y2);
	x2 -= drawState.camera_x;
	y2 -= drawState.camera_y;

	int temp;

	if (x1 > x2) {
		temp = x1;
		x1 = x2;
		x2 = temp;
	}
	if (y1 > y2) {
		temp = y1;
		y1 = y2;
		y2 = temp;
	}

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	int const censusX1 = max(x1, (int)drawState.clip_xb);
	int const censusX2 = min(x2, (int)drawState.clip_xe - 1);
	int const censusY1 = max(y1, (int)drawState.clip_yb);
	int const censusY2 = min(y2, (int)drawState.clip_ye - 1);
	if (censusX1 <= censusX2 && censusY1 <= censusY2) {
		censusCommand(CensusRectFill, true,
		              (uint32_t)(censusX2 - censusX1 + 1) *
		              (uint32_t)(censusY2 - censusY1 + 1),
		              censusX1, censusY1, censusX2, censusY2);
	}
#endif

#if defined(FAKE08_GFX_CPU_CMDS)
	int const cpuX1 = max(x1, (int)drawState.clip_xb);
	int const cpuX2 = min(x2, (int)drawState.clip_xe - 1);
	int const cpuY1 = max(y1, (int)drawState.clip_yb);
	int const cpuY2 = min(y2, (int)drawState.clip_ye - 1);
	if (cpuX1 <= cpuX2 && cpuY1 <= cpuY2 &&
	    cpuQueueSolid(CpuCommandRectFill,
	                  cpuX1, cpuY1, cpuX2, cpuY2))
		return;
#endif

#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
	if (_memory->hwState.screenDataMemMapping == 0x60 &&
	    _memory->hwState.colorBitmask == 0xff &&
	    drawState.fillPattern[0] == 0 && drawState.fillPattern[1] == 0 &&
	    x2 >= drawState.clip_xb && x1 < drawState.clip_xe &&
	    y2 >= drawState.clip_yb && y1 < drawState.clip_ye) {
		x1 = clamp(x1, (int)drawState.clip_xb, (int)drawState.clip_xe - 1);
		x2 = clamp(x2, (int)drawState.clip_xb, (int)drawState.clip_xe - 1);
		y1 = clamp(y1, (int)drawState.clip_yb, (int)drawState.clip_ye - 1);
		y2 = clamp(y2, (int)drawState.clip_yb, (int)drawState.clip_ye - 1);
		n64_graphics_rsp_fill_rect(GetP8FrameBufferRaw(), x1, y1, x2, y2,
		                           getDrawPalMappedColor(drawState.color));
		return;
	}
#endif

    /* Solid rects are the common case. Clip the rectangle once instead of
    ** calling _private_h_line for every requested row (including arbitrarily
    ** many rows above/below the screen), and map the pen once. */
    if (g_rectSolidFastMode == 1 &&
        _memory->hwState.colorBitmask == 0xff &&
        drawState.fillPattern[0] == 0 && drawState.fillPattern[1] == 0) {
        if (x2 < drawState.clip_xb || x1 >= drawState.clip_xe ||
            y2 < drawState.clip_yb || y1 >= drawState.clip_ye)
            return;

        x1 = clamp(x1, (int)drawState.clip_xb, (int)drawState.clip_xe - 1);
        x2 = clamp(x2, (int)drawState.clip_xb, (int)drawState.clip_xe - 1);
        y1 = clamp(y1, (int)drawState.clip_yb, (int)drawState.clip_ye - 1);
        y2 = clamp(y2, (int)drawState.clip_yb, (int)drawState.clip_ye - 1);

        uint8_t *const screen = GetP8FrameBuffer();
        uint8_t const color = getDrawPalMappedColor(drawState.color);
        uint8_t const packed = (uint8_t)(color * 0x11);
        bool const leftHalf = (x1 & 1) != 0;
        bool const rightHalf = (x2 & 1) == 0;
        int const middleX = x1 + (leftHalf ? 1 : 0);
        int const middleEnd = x2 - (rightHalf ? 1 : 0);
        int const middleBytes = middleEnd >= middleX
            ? (middleEnd - middleX + 1) >> 1 : 0;

        for (int y = y1; y <= y2; ++y) {
            uint8_t *const row = screen + (y << 6);
            if (x1 == x2) {
                uint8_t &pixel = row[x1 >> 1];
                pixel = (x1 & 1) ? (uint8_t)((pixel & 0x0f) | (color << 4))
                                 : (uint8_t)((pixel & 0xf0) | color);
                continue;
            }
            if (leftHalf) {
                uint8_t &pixel = row[x1 >> 1];
                pixel = (uint8_t)((pixel & 0x0f) | (color << 4));
            }
            if (middleBytes > 0)
                memset(row + (middleX >> 1), packed, (size_t)middleBytes);
            if (rightHalf) {
                uint8_t &pixel = row[x2 >> 1];
                pixel = (uint8_t)((pixel & 0xf0) | color);
            }
        }
        return;
    }

    /* A patterned fill repeats every four pixels. Precompute the two packed
    ** bytes for each of its four rows, including transparent alternate-color
    ** nibbles, then operate on two pixels at a time. */
    if (g_rectSolidFastMode == 1 &&
        _memory->hwState.colorBitmask == 0xff) {
        if (x2 < drawState.clip_xb || x1 >= drawState.clip_xe ||
            y2 < drawState.clip_yb || y1 >= drawState.clip_ye)
            return;

        x1 = clamp(x1, (int)drawState.clip_xb, (int)drawState.clip_xe - 1);
        x2 = clamp(x2, (int)drawState.clip_xb, (int)drawState.clip_xe - 1);
        y1 = clamp(y1, (int)drawState.clip_yb, (int)drawState.clip_ye - 1);
        y2 = clamp(y2, (int)drawState.clip_yb, (int)drawState.clip_ye - 1);

        uint16_t const pattern = (uint16_t)drawState.fillPattern[0] |
                                 ((uint16_t)drawState.fillPattern[1] << 8);
        uint8_t const primary = getDrawPalMappedColor(drawState.color);
        uint8_t const alternate = getDrawPalMappedColor(drawState.color >> 4);
        bool const transparent =
            (drawState.fillPatternTransparencyBit & 1) != 0;
        uint8_t value[4][2];
        uint8_t mask[4][2];
        for (int py = 0; py < 4; ++py) {
            for (int phase = 0; phase < 2; ++phase) {
                uint8_t v = 0;
                uint8_t m = 0;
                for (int nibble = 0; nibble < 2; ++nibble) {
                    int const px = phase * 2 + nibble;
                    int const bit = 15 - (px + py * 4);
                    bool const alt = ((pattern >> bit) & 1) != 0;
                    if (!(alt && transparent)) {
                        uint8_t const c = alt ? alternate : primary;
                        v |= (uint8_t)(c << (nibble * 4));
                        m |= (uint8_t)(0x0f << (nibble * 4));
                    }
                }
                value[py][phase] = v;
                mask[py][phase] = m;
            }
        }

        int const firstByte = x1 >> 1;
        int const lastByte = x2 >> 1;
        uint8_t *const screen = GetP8FrameBuffer();
        for (int y = y1; y <= y2; ++y) {
            uint8_t *const row = screen + (y << 6);
            int const py = y & 3;
            for (int b = firstByte; b <= lastByte; ++b) {
                uint8_t m = mask[py][b & 1];
                if (b == firstByte && (x1 & 1)) m &= 0xf0;
                if (b == lastByte && !(x2 & 1)) m &= 0x0f;
                uint8_t const v = value[py][b & 1];
                if (m == 0xff)
                    row[b] = v;
                else if (m != 0)
                    row[b] = (uint8_t)((row[b] & ~m) | (v & m));
            }
        }
        return;
    }

	for (int y = y1; y <= y2; y++) {
		_private_h_line(x1, x2, y);
	}
}

#include <cmath>

int Graphics::_getRRectCutAmount(int radius, int row) {
    //reverse engineered look up tables for pixel perfect matches (and speed)
    if (radius == 6) {
        static int cuts[] = {5,3,2,1,1,0};
        return (row < 6) ? cuts[row] : 0;
    } else if (radius == 7) {
        static int cuts[] = {6,4,3,2,1,1,0};
        return (row < 7) ? cuts[row] : 0;
    } else if (radius == 8) {
        static int cuts[] = {7,5,3,2,2,1,1,0};
        return (row < 8) ? cuts[row] : 0;
    } else if (radius == 9) {
        static int cuts[] = {7,5,4,3,2,1,1,0};
        return (row < 8) ? cuts[row] : 0;
    } else if (radius == 10) {
        static int cuts[] = {7,5,4,3,2,1,1,0};
        return (row < 8) ? cuts[row] : 0;
    } else if (radius == 11 || radius == 12) {
        static int cuts[] = {9,7,5,4,3,2,2,1,1,0,0};
        return (row < 11) ? cuts[row] : 0;
    } else if (radius == 13 || radius == 14) {
        static int cuts[] = {11,8,7,5,4,3,3,2,1,1,1,0,0};
        return (row < 13) ? cuts[row] : 0;
    } else if (radius == 15 || radius == 16) {
        static int cuts[] = {13,10,8,7,5,4,4,3,2,2,1,1,1,0,0};
        return (row < 15) ? cuts[row] : 0;
    } else {
		//not pixel perfect, but it is rounded
        if (row >= radius) return 0;
        
        // Calculate using circle equation
        double y = static_cast<double>(radius - row - 1);
        double discriminant = static_cast<double>(radius * radius) - (y * y);
        
        if (discriminant <= 0) return 0;
        
        double x = static_cast<double>(radius) - std::sqrt(discriminant);
        int cut = static_cast<int>(x + 0.5) - 1;
        
        // Handle the tail end where cuts often stay at 1 for multiple rows
        // This prevents premature jumps to 0
        if (cut == 0 && row < radius - 1) {
            double tail_y = static_cast<double>(radius - row);
            if (tail_y <= 2.5) {
                cut = 1;
            }
        }
        
        return (cut < 0) ? 0 : cut;
    }
}

void Graphics::rrect(int x, int y, int w, int h, int r) {
	this->rrect(x, y, w, h, r, _memory->drawState.color);
}

void Graphics::rrect(int x, int y, int w, int h, int r, uint8_t col) {
	color(col);

	// Pico 8 docs say: "The radius used is clamped to fall the range 0 .. min(width,height)/2."
	int maxRadius = (w < h ? w : h) / 2;
	if (r > maxRadius) {
		r = maxRadius;
	}
	
	// no radius: fall back to rect
	if (r <= 0) {
		this->rect(x, y, x + w - 1, y + h - 1, col);
		return;
	}

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackShape,
	                  censusClampPixels(2ull *
	                      ((uint64_t)max(w, 0) + (uint64_t)max(h, 0))));
#endif

	applyCameraToPoint(&x, &y);

	for (int row = 0; row < h; row++) {
		int cutAmount = 0;
		
		if (row < r) {
			//top half
			if (r <= 5) {
				cutAmount = r - 1 - row;
			} else {
				int yFromCorner = row;
				int rSquared = r * r;
				
				int maxX = 0;
				for (int testX = 0; testX < r; testX++) {
					if (testX * testX + yFromCorner * yFromCorner <= rSquared) {
						maxX = testX;
					}
				}
				
				cutAmount = r - 1 - maxX;
			}
		} else if (row >= h - r) {
			// bottom half
			int bottomRow = h - 1 - row;
			if (r <= 5) {
				cutAmount = r - 1 - bottomRow;
			} else {
				cutAmount = _getRRectCutAmount(r, bottomRow);
			}
		}
		
		if (cutAmount < 0) cutAmount = 0;
		if (cutAmount * 2 >= w) cutAmount = (w - 1) / 2;
		
		int lineStart = x + cutAmount;
		int lineEnd = x + w - 1 - cutAmount;
		
		if (lineStart <= lineEnd) {
			if (row == 0 || row == h - 1) {
				_private_h_line(lineStart, lineEnd, y + row);
			} else {
				_safeSetPixelFromPen(lineStart, y + row);
				if (lineStart != lineEnd) {
					_safeSetPixelFromPen(lineEnd, y + row);
				}
			}
		}
	}
}

void Graphics::rrectfill(int x, int y, int w, int h, int r) {
	this->rrectfill(x, y, w, h, r, _memory->drawState.color);
}

void Graphics::rrectfill(int x, int y, int w, int h, int r, uint8_t col) {
	color(col);

	// Pico 8 docs say: "The radius used is clamped to fall the range 0 .. min(width,height)/2."
	int maxRadius = (w < h ? w : h) / 2;
	if (r > maxRadius) {
		r = maxRadius;
	}
	
	// no radius: fall back to rectfill
	if (r <= 0) {
		this->rectfill(x, y, x + w - 1, y + h - 1, col);
		return;
	}

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackShape,
	                  censusArea(max(w, 0), max(h, 0)));
#endif

	applyCameraToPoint(&x, &y);

	for (int row = 0; row < h; row++) {
		int cutAmount = 0;
		
		if (row < r) {
			//top half
			if (r <= 5) {
				// Small radius appear to be a simple stepping pattern
				cutAmount = r - 1 - row;
			} else {
				// Large radius: use pixel perfect look ups with fallback
				cutAmount = _getRRectCutAmount(r, row);
			}
		} else if (row >= h - r) {
			//bottom half
			int bottomRow = h - 1 - row;
			if (r <= 5) {
				cutAmount = r - 1 - bottomRow;
			} else {
				cutAmount = _getRRectCutAmount(r, bottomRow);
			}
		}
		
		if (cutAmount < 0) cutAmount = 0;
		if (cutAmount * 2 >= w) cutAmount = (w - 1) / 2;
		
		int lineStart = x + cutAmount;
		int lineEnd = x + w - 1 - cutAmount;
		
		if (lineStart <= lineEnd) {
			_private_h_line(lineStart, lineEnd, y + row);
		}
	}
}

fix32 Graphics::fillp(fix32 pat) {
	int32_t prev = (_memory->drawState.fillPattern[0] << 16)
                 | (_memory->drawState.fillPattern[1] << 24)
                 | (_memory->drawState.fillPatternTransparencyBit << 8);

	uint8_t patByte0 = pat.bits() >> 16;
	uint8_t patByte1 = pat.bits() >> 24;

	uint8_t patTranspByte = pat.bits() >> 15;

	_memory->drawState.fillPattern[0] = patByte0;
	_memory->drawState.fillPattern[1] = patByte1;

	_memory->drawState.fillPatternTransparencyBit = patTranspByte & 1;

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	int32_t const next = (_memory->drawState.fillPattern[0] << 16)
	                   | (_memory->drawState.fillPattern[1] << 24)
	                   | (_memory->drawState.fillPatternTransparencyBit << 8);
	if (next != prev) censusMarkRasterState(CensusStateFill);
#endif

	return z8::fix32::frombits(prev);
}


int Graphics::drawCharacter(
	uint8_t ch,
	int x,
	int y,
	uint8_t fgColor,
	uint8_t bgColor,
	uint8_t printMode,
	int forceCharWidth,
	int forceCharHeight) {
	int extraCharWidth = 0;

	bool useCustomFont = (printMode & PRINT_MODE_CUSTOM_FONT) == PRINT_MODE_CUSTOM_FONT;
	int defaultCharWidth = useCustomFont ? _memory->data[0x5600] : 4;
	int defaultWideCharWidth = useCustomFont ? _memory->data[0x5601] : 8;
	int defaultCharHeight = useCustomFont ? _memory->data[0x5602] : 5;

	if (ch > 0x0f) {
		// Determine render width:
		// - If forceCharWidth is set (0-3 via \^x), use it to limit rendering
		// - For custom fonts without forced width, render all 8 columns (charWidth only affects cursor)
		// - For standard font, use defaultCharWidth (glyph data matches the width)
		bool widthIsForced = forceCharWidth > -1 && forceCharWidth < 4;
		uint8_t renderWidth;
		if (widthIsForced) {
			renderWidth = ch < 0x80 ? forceCharWidth : (forceCharWidth + 4);
		} else if (useCustomFont) {
			renderWidth = 8; // Custom fonts: render all 8 columns
		} else {
			renderWidth = ch < 0x80 ? defaultCharWidth : defaultWideCharWidth; // Standard font
		}

		if (ch >= 0x80) {
			extraCharWidth = defaultWideCharWidth - defaultCharWidth;
		}

		// Height: use forced height if set, otherwise use defaultCharHeight from font metadata
		uint8_t renderHeight = forceCharHeight > -1 && forceCharHeight < 5 ? forceCharHeight : defaultCharHeight;
		
		auto result = drawCharacterFromBytes(
			useCustomFont ? &(_memory->data[0x5600 + ch*8]) : &(defaultFontBinaryData[ch*8]),
			x,
			y,
			fgColor,
			bgColor,
			printMode,
			renderWidth,
			renderHeight
		);
		extraCharWidth += get<0>(result);
	}

	if ((printMode & PRINT_MODE_ON) == PRINT_MODE_ON){
		return 0;
	}

	return extraCharWidth;
}

std::tuple<int, int> Graphics::drawCharacterFromBytes(
	uint8_t chBytes[],
	int x,
	int y,
	uint8_t fgColor,
	uint8_t bgColor,
	uint8_t printMode,
	uint8_t charWidth,
	uint8_t charHeight) {
	applyCameraToPoint(&x, &y);
	uint8_t *screenBuffer = GetP8FrameBuffer();
	
	int extraCharWidth = 0;
	int extraCharHeight = 0;
	int wFactor = 1;
	int hFactor = 1;
	bool evenPxOnly = false;
	bool invertColors = false;
	bool solidBg = false;

	if ((printMode & PRINT_MODE_ON) == PRINT_MODE_ON){
		if ((printMode & PRINT_MODE_WIDE) == PRINT_MODE_WIDE) {
			wFactor = 2;
			extraCharWidth = charWidth;
		}
		if((printMode & PRINT_MODE_TALL) == PRINT_MODE_TALL) {
			hFactor = 2;
			extraCharHeight = charHeight;
		}
		if((printMode & PRINT_MODE_STRIPEY) == PRINT_MODE_STRIPEY) {
			//draw every other pixel-- also kinda broken on pico 8 0.2.4 
			evenPxOnly = true;
		}
		if((printMode & PRINT_MODE_INVERTED) == PRINT_MODE_INVERTED) {
			invertColors = true;
		}
		if((printMode & PRINT_MODE_SOLID_BG) == PRINT_MODE_SOLID_BG) {
			solidBg = true;
		}
	}

	std::tuple<int, int> retVal (extraCharWidth, extraCharHeight);

	fgColor &= 0x0f;
	bgColor &= 0x0f;

	// Font data is always 8 bytes per character (8 rows of 8 pixels), even if charHeight or charWidth > 8
	// Rows/Cols beyond 8 should be blank (charHeight > 8 affects line spacing, not glyph size)
	const int maxFontDataRows = 8;
	//wFactor and hFactor are only ever 1 or 2, so the per-pixel divides by
	//them -- two hardware divides on VR4300, ~37 cycles apiece -- are shifts
	const int wShift = wFactor - 1;
	const int hShift = hFactor - 1;
	//a glyph never draws past its 8x8 of font data, whatever the char metrics say
	const int destW = min(charWidth * wFactor, maxFontDataRows << wShift);
	const int destH = min(charHeight * hFactor, maxFontDataRows << hShift);

	auto &drawState = _memory->drawState;
	//clip the whole glyph once instead of testing every pixel. The screen
	//bound is belt and braces: clip() clamps to 128, but a cart can poke
	//0x5f20-0x5f23 past it, and then the old per-pixel path wrote outside
	//the frame buffer.
	const int rx0 = max(0, (int)drawState.clip_xb - x);
	const int rx1 = min(min(destW, (int)drawState.clip_xe - x), 128 - x);
	const int ry0 = max(0, (int)drawState.clip_yb - y);
	const int ry1 = min(min(destH, (int)drawState.clip_ye - y), 128 - y);
	if (rx0 >= rx1 || ry0 >= ry1) {
		return retVal;
	}

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackText,
	                  (uint32_t)(rx1 - rx0) * (uint32_t)(ry1 - ry0));
#endif

	//at most 16 dest columns, so at most 9 screen bytes
	const int firstByte = (x + rx0) >> 1;
	const int nBytes = ((x + rx1 - 1) >> 1) - firstByte + 1;
	const uint32_t colRange = ((1u << rx1) - 1) & ~((1u << rx0) - 1);

	// One stamp per glyph row: the nibbles to write, and a mask of which
	// nibbles the row owns. Tall mode repeats each row and stripey mode
	// blanks every other one, so at most nine distinct rows exist -- build
	// each the first time it is needed, then the blit is a byte at a time.
	const int blankSlot = maxFontDataRows;
	uint8_t stampVal[maxFontDataRows + 1][9];
	uint8_t stampMask[maxFontDataRows + 1][9];
	bool stampBuilt[maxFontDataRows + 1] = { false };

	auto buildStamp = [&](int slot, uint8_t rowBits) {
		//expand the row's 8 font columns into up to 16 destination columns
		uint32_t on = 0;
		for (int fontCol = 0; fontCol < maxFontDataRows; fontCol++) {
			if (!(BITMASK(fontCol) & rowBits)) {
				continue;
			}
			const int base = fontCol << wShift;
			on |= 1u << base;
			//wide mode doubles each column, unless stripey drops the odd half
			if (wFactor == 2 && !evenPxOnly) {
				on |= 2u << base;
			}
		}
		const uint32_t fg = (invertColors ? ~on : on) & colRange;
		const uint32_t bg = solidBg ? (colRange & ~fg) : 0;

		for (int b = 0; b < nBytes; b++) {
			//low nibble is the even screen pixel, high nibble the odd one
			const int relLo = ((firstByte + b) << 1) - x;
			const int relHi = relLo + 1;
			uint8_t val = 0;
			uint8_t mask = 0;
			if (relLo >= 0) {
				if ((fg >> relLo) & 1) { val |= fgColor; mask |= 0x0f; }
				else if ((bg >> relLo) & 1) { val |= bgColor; mask |= 0x0f; }
			}
			if ((fg >> relHi) & 1) { val |= (uint8_t)(fgColor << 4); mask |= 0xf0; }
			else if ((bg >> relHi) & 1) { val |= (uint8_t)(bgColor << 4); mask |= 0xf0; }
			stampVal[slot][b] = val;
			stampMask[slot][b] = mask;
		}
		stampBuilt[slot] = true;
	};

	for (int relDestY = ry0; relDestY < ry1; relDestY++) {
		const int fontRow = relDestY >> hShift;
		const bool stripedRow = evenPxOnly && hFactor == 2 && (relDestY & 1);
		const int slot = stripedRow ? blankSlot : fontRow;
		if (!stampBuilt[slot]) {
			buildStamp(slot, stripedRow ? 0 : chBytes[fontRow]);
		}

		uint8_t *row = screenBuffer + ((y + relDestY) << 6) + firstByte;
		const uint8_t *val = stampVal[slot];
		const uint8_t *mask = stampMask[slot];
		for (int b = 0; b < nBytes; b++) {
			//a byte the glyph owns outright is a plain store, no read needed
			if (mask[b] == 0xff) {
				row[b] = val[b];
			} else if (mask[b]) {
				row[b] = (row[b] & ~mask[b]) | val[b];
			}
		}
	}

	return retVal;
}

void Graphics::spr(
	int n,
	int x,
	int y,
	fix32 w = 1.0,
	fix32 h = 1.0,
	bool flip_x = false,
	bool flip_y = false) 
{
#if defined(FAKE08_GFX_SPRITE_BATCH)
	if (w == fix32(1) && h == fix32(1) && !flip_x && !flip_y &&
	    cpuQueueSprite(n, x, y))
		return;
#endif
	int spr_x = (n % 16) * 8;
	int spr_y = (n / 16) * 8;
	int16_t spr_w = (int16_t)(w * (fix32)8);
	int16_t spr_h = (int16_t)(h * (fix32)8);
	copySpriteToScreen(GetP8SpriteSheetBuffer(), x, y, spr_x, spr_y, spr_w, spr_h, flip_x, flip_y);
}

void Graphics::drawSpriteBatch(const SpriteBatchItem* items, unsigned count) {
	if (items == nullptr || count == 0) return;
	// Keep the mature byte blitter authoritative. The trace-side win under test
	// is coarse phase separation: collect compact calls while the VM is hot,
	// then run sprites consecutively while the graphics code is hot.
	for (unsigned i = 0; i < count; ++i)
		spr(items[i].sprite, items[i].x, items[i].y,
		    fix32(1), fix32(1), false, false);
}

void Graphics::sspr(
        int sx,
        int sy,
        int sw,
        int sh,
        int dx,
        int dy,
        int dw,
        int dh,
        bool flip_x = false,
        bool flip_y = false)
{
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusUnsupported(CensusFallbackStretch,
	                  censusClampPixels(
	                      censusMagnitude((int64_t)dw) *
	                      censusMagnitude((int64_t)dh)));
#endif
	copyStretchSpriteToScreen(GetP8SpriteSheetBuffer(), sx, sy, sw, sh, dx, dy, dw, dh, flip_x, flip_y);
}

bool Graphics::fget(uint8_t n, uint8_t f){
	return (this->fget(n) >> f) & 1;
}

uint8_t Graphics::fget(uint8_t n){
	return _memory->spriteFlags[n];
}

void Graphics::fset(uint8_t n, uint8_t f, bool v){
	if (v) {
		fset(n, fget(n) | (1 << f));
	}
	else {
		fset(n, fget(n) & ~(1 << f));
	}
}

void Graphics::fset(uint8_t n, uint8_t v){
	_memory->spriteFlags[n] = v;
}

uint8_t Graphics::sget(uint8_t x, uint8_t y){
	if (IS_VALID_SPR_IDX(x, y)) {
#if (defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)) || \
    defined(FAKE08_GFX_CPU_CMDS)
		uint8_t const mapping = _memory->hwState.spriteSheetMemMapping;
		int const base = mapping == 0 ? 0 : mapping == 0x60 ? 0x6000
		               : mapping >= 0x80 ? (int)mapping << 8 : 0;
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
		n64CommandCensusMemoryRead(base + ((int)y << 6) + (x >> 1), 1);
#endif
#if defined(FAKE08_GFX_CPU_CMDS)
		cpuCommandMemoryRead(base + ((int)y << 6) + (x >> 1), 1);
#endif
#endif
		return getPixelNibble(x, y, GetP8SpriteSheetBuffer());
	}
	return 0;
}

void Graphics::sset(uint8_t x, uint8_t y, uint8_t c){
	if (IS_VALID_SPR_IDX(x, y)) {
#if (defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)) || \
    defined(FAKE08_GFX_CPU_CMDS)
		uint8_t const mapping = _memory->hwState.spriteSheetMemMapping;
		int const base = mapping == 0 ? 0 : mapping == 0x60 ? 0x6000
		               : mapping >= 0x80 ? (int)mapping << 8 : 0;
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
		n64CommandCensusMemoryWrite(base + ((int)y << 6) + (x >> 1), 1);
#endif
#if defined(FAKE08_GFX_CPU_CMDS)
		cpuCommandMemoryWrite(base + ((int)y << 6) + (x >> 1), 1);
#endif
#endif
#if defined(__N64__) && defined(FAKE08_GFX_RSP_CMDS)
		n64_graphics_rsp_sync_for_cpu();
#endif
		setPixelNibble(x, y, c, GetP8SpriteSheetBuffer());
	}
	return;
}

std::tuple<int16_t, int16_t> Graphics::camera() {
	return this->camera(0, 0);
}

std::tuple<int16_t, int16_t> Graphics::camera(int16_t x, int16_t y) {
	std::tuple<int16_t, int16_t> prev (_memory->drawState.camera_x, _memory->drawState.camera_y);

#if defined(FAKE08_GFX_SPRITE_BATCH)
	if (get<0>(prev) != x || get<1>(prev) != y) flushCpuCommands();
#endif

	_memory->drawState.camera_x = x;
	_memory->drawState.camera_y = y;

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	if (get<0>(prev) != x || get<1>(prev) != y) censusMarkSubmitState();
#endif

	return prev;
}

std::tuple<uint8_t, uint8_t, uint8_t, uint8_t> Graphics::clip() {
	return this->clip(0, 0, 128, 128);
}

std::tuple<uint8_t, uint8_t, uint8_t, uint8_t> Graphics::clip(int x, int y, int w, int h) {
	auto prev = std::make_tuple(
		_memory->drawState.clip_xb,
		_memory->drawState.clip_xe,
		_memory->drawState.clip_yb,
		_memory->drawState.clip_ye 
	);

	int xe = x + w;
	int ye = y + h;
	uint8_t const xb = clampCoordToScreenDims(x);
	uint8_t const yb = clampCoordToScreenDims(y);
	uint8_t const clippedXe = clampCoordToScreenDims(xe);
	uint8_t const clippedYe = clampCoordToScreenDims(ye);
#if defined(FAKE08_GFX_SPRITE_BATCH)
	if (get<0>(prev) != xb || get<1>(prev) != clippedXe ||
	    get<2>(prev) != yb || get<3>(prev) != clippedYe)
		flushCpuCommands();
#endif
	_memory->drawState.clip_xb = xb;
	_memory->drawState.clip_yb = yb;
	_memory->drawState.clip_xe = clippedXe;
	_memory->drawState.clip_ye = clippedYe;

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	if (get<0>(prev) != _memory->drawState.clip_xb ||
	    get<1>(prev) != _memory->drawState.clip_xe ||
	    get<2>(prev) != _memory->drawState.clip_yb ||
	    get<3>(prev) != _memory->drawState.clip_ye)
		censusMarkSubmitState();
#endif

	return prev;
}


const Graphics::MapGeometry& Graphics::getMapGeometry(){
	const uint8_t mapping = _memory->hwState.mapMemMapping;
	const uint8_t width = _memory->hwState.widthOfTheMap;
	const int key = (mapping << 8) | width;

	if (key == _mapGeometry.key) {
		return _mapGeometry;
	}
	_mapGeometry.key = key;

	_mapGeometry.bigMap = mapping >= 0x80;
	_mapGeometry.mapSize = _mapGeometry.bigMap
		? 0x10000 - (mapping << 8)
		: 8192;
	_mapGeometry.mapW = width == 0 ? 256 : width;
	_mapGeometry.mapH = _mapGeometry.mapSize / _mapGeometry.mapW;
	_mapGeometry.bigMapOffset = 0x8000 - _mapGeometry.mapSize;

	return _mapGeometry;
}

uint8_t Graphics::mget(int celx, int cely){
	const MapGeometry& geo = getMapGeometry();

	if (celx < 0 || celx >= geo.mapW || cely < 0 || cely >= geo.mapH) {
        return 0;
	}

	const int idx = cely * geo.mapW + celx;

	if (geo.bigMap){
		return _memory->userData[geo.bigMapOffset + idx];
	}
	else {
		if (idx < 4096) {
			return _memory->mapData[idx];
		}
		else if (idx < 8192){
			return _memory->spriteSheetData[idx];
		}
	}

	return 0;
}

void Graphics::mset(int celx, int cely, uint8_t snum){
	const MapGeometry& geo = getMapGeometry();

	if (celx < 0 || celx >= geo.mapW || cely < 0 || cely >= geo.mapH) {
        return;
	}

	const int idx = cely * geo.mapW + celx;

	if (geo.bigMap){
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
		n64CommandCensusMemoryWrite(
			((int)_memory->hwState.mapMemMapping << 8) + idx, 1);
#endif
#if defined(FAKE08_GFX_CPU_CMDS)
		cpuCommandMemoryWrite(
			((int)_memory->hwState.mapMemMapping << 8) + idx, 1);
#endif
		_memory->userData[geo.bigMapOffset + idx] = snum;
	}
	else {
		if (idx < 4096)  {
			_memory->mapData[idx] = snum;
		}
		else if (idx < 8192) {
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
			n64CommandCensusMemoryWrite(idx, 1);
#endif
#if defined(FAKE08_GFX_CPU_CMDS)
			cpuCommandMemoryWrite(idx, 1);
#endif
			_memory->spriteSheetData[idx] = snum;
		}
	}
}

void Graphics::map(int celx, int cely, int sx, int sy, int celw, int celh) {
	map(celx, cely, sx, sy, celw, celh, 0);
}

void Graphics::map(int celx, int cely, int sx, int sy, int celw, int celh, uint8_t layer) {
	if (celw <= 0 || celh <= 0) return;

	// Walk only the cells that can land inside the clip rectangle. The cells
	// outside it were never drawn -- copySpriteToScreen threw them away -- but
	// reaching that decision cost an mget, usually an fget, and a call whose
	// prologue computes the camera transform and four clip edges. PICO-8's
	// idiomatic full-map draw asks for the whole 128x64 map when a 128x128
	// screen can show at most 17x17 cells, and carts issue several of those
	// per frame for parallax layers, so the overwhelming majority of that work
	// produced nothing. It was not just wasted cycles either: walking the full
	// map streamed the map and sprite sheet through an 8K direct-mapped
	// D-cache on every call, evicting whatever the Lua interpreter had live.
	//
	// A cell drawn at (sx + 8x, sy + 8y) covers screen columns
	// [sx + 8x - camera_x, +8) once copySpriteToScreen applies the camera, and
	// survives its clip test iff that span overlaps [clip_xb, clip_xe) -- xb
	// inclusive, xe exclusive, matching the comparisons there. Inverting that
	// gives the cell range. The bounds are derived rather than assumed because
	// sx/sy and the camera are independent and either may be negative; a
	// degenerate clip (xb >= xe, or the zeroed state before the first cls)
	// falls out as an empty range, which is what the per-sprite test did too.
	// Do the once-per-call inverse transform at full coordinate width. Lua
	// numbers can reach either int limit, where sx-camera and the old -INT_MIN
	// division formulas overflow before clipping has a chance to reject them.
	// Quotient/remainder forms avoid negating the dividend as well.
	auto floorDiv8 = [](int64_t a) {
		int64_t const q = a / 8;
		return q - (a % 8 < 0);
	};
	auto ceilDiv8 = [](int64_t a) {
		int64_t const q = a / 8;
		return q + (a % 8 > 0);
	};

	const auto &drawState = _memory->drawState;

	const int64_t baseX = (int64_t)sx - drawState.camera_x;
	const int64_t baseY = (int64_t)sy - drawState.camera_y;

	int64_t xStartWide = ceilDiv8((int64_t)drawState.clip_xb - baseX - 7);
	int64_t yStartWide = ceilDiv8((int64_t)drawState.clip_yb - baseY - 7);
	int64_t xEndWide = floorDiv8((int64_t)drawState.clip_xe - baseX - 1);
	int64_t yEndWide = floorDiv8((int64_t)drawState.clip_ye - baseY - 1);

	if (xStartWide < 0) xStartWide = 0;
	if (yStartWide < 0) yStartWide = 0;
	if (xEndWide > (int64_t)celw - 1) xEndWide = (int64_t)celw - 1;
	if (yEndWide > (int64_t)celh - 1) yEndWide = (int64_t)celh - 1;
	if (xStartWide > xEndWide || yStartWide > yEndWide) return;

	// map() is also the producer for the complete tile-address run. Resolve its
	// geometry and clip the source rectangle once rather than calling mget()
	// through a bounds/mapping helper for every visible cell. Reads still occur
	// immediately before each draw, in row-major order, so framebuffer/sprite
	// aliases retain their observable self-modifying behavior.
	MapGeometry const &mapGeo = getMapGeometry();
	if (_mapDirectReadEnabled) {
		// Cart coordinates are normally tiny. Keep that path in 32-bit MIPS
		// arithmetic, but use widened bounds for hostile numeric arguments so
		// negating INT_MIN cannot invoke signed overflow.
		if (celx >= -32768 && celx <= 32767 &&
		    cely >= -32768 && cely <= 32767) {
			if (xStartWide < -celx) xStartWide = -celx;
			if (yStartWide < -cely) yStartWide = -cely;
			if (xEndWide > mapGeo.mapW - celx - 1)
				xEndWide = mapGeo.mapW - celx - 1;
			if (yEndWide > mapGeo.mapH - cely - 1)
				yEndWide = mapGeo.mapH - cely - 1;
		} else {
			int64_t const sourceXStart = -(int64_t)celx;
			int64_t const sourceYStart = -(int64_t)cely;
			int64_t const sourceXEnd = (int64_t)mapGeo.mapW - celx - 1;
			int64_t const sourceYEnd = (int64_t)mapGeo.mapH - cely - 1;
			if (xStartWide < sourceXStart) xStartWide = sourceXStart;
			if (yStartWide < sourceYStart) yStartWide = sourceYStart;
			if (xEndWide > sourceXEnd) xEndWide = sourceXEnd;
			if (yEndWide > sourceYEnd) yEndWide = sourceYEnd;
		}
		if (xStartWide > xEndWide || yStartWide > yEndWide) return;
	}
	int const xStart = (int)xStartWide;
	int const yStart = (int)yStartWide;
	int const xEnd = (int)xEndWide;
	int const yEnd = (int)yEndWide;

	// A map tile is always an unflipped 8x8 sprite. When its material, mappings,
	// phase, and clip are ordinary, keep that invariant all the way into a tiny
	// fixed kernel instead of rebuilding camera, clipping, sheet bounds,
	// palette tables, and buffer mappings in the general spr() blitter for every
	// cell. The guards preserve the mature path for every unusual PICO-8 mode.
	static const uint8_t defaultDrawPalette[16] = {
		0x10, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
	};
	bool const useTileKernel = _mapTileKernelEnabled &&
#if defined(__N64__) && (defined(FAKE08_GFX_RSP_CMDS) || \
                         defined(FAKE08_GFX_CMD_CENSUS))
		false &&
#endif
#if defined(FAKE08_GFX_SPRITE_BATCH)
		false &&
#endif
		_memory->hwState.screenDataMemMapping == 0x60 &&
		_memory->hwState.spriteSheetMemMapping == 0 &&
		_memory->hwState.colorBitmask == 0xff &&
		memcmp(drawState.drawPaletteMap, defaultDrawPalette, 16) == 0 &&
		(_mapPhasedTileKernelEnabled || ((baseX & 7) == 0));
	uint8_t *const tileScreen = useTileKernel ? GetP8FrameBuffer() : nullptr;
	uint8_t *const tileSheet = useTileKernel ? GetP8SpriteSheetBuffer() : nullptr;

	for (int y = yStart; y <= yEnd; y++) {
		int mapIndex = _mapDirectReadEnabled
			? (cely + y) * mapGeo.mapW + celx + xStart
			: 0;
		for (int x = xStart; x <= xEnd; x++) {
			uint8_t cell;
			if (_mapDirectReadEnabled) {
				if (mapGeo.bigMap)
					cell = _memory->userData[mapGeo.bigMapOffset + mapIndex];
				else if (mapIndex < 4096)
					cell = _memory->mapData[mapIndex];
				else
					cell = _memory->spriteSheetData[mapIndex];
				++mapIndex;
			} else {
				int64_t const sourceX = (int64_t)celx + x;
				int64_t const sourceY = (int64_t)cely + y;
				cell = sourceX < INT_MIN || sourceX > INT_MAX ||
				       sourceY < INT_MIN || sourceY > INT_MAX
				     ? 0 : mget((int)sourceX, (int)sourceY);
			}
			if (cell && ((layer == 0) ||
			    ((_mapDirectReadEnabled ? _memory->spriteFlags[cell]
			                            : fget(cell)) & layer))) {
				// The clipped cell is at most seven pixels outside the 128x128
				// viewport, so reconstruct the API coordinate from that bounded
				// screen position instead of overflowing sx + x*8.
				int const screenX = (int)(baseX + (int64_t)x * 8);
				int const screenY = (int)(baseY + (int64_t)y * 8);
				int const destX = screenX + drawState.camera_x;
				int const destY = screenY + drawState.camera_y;
				if (useTileKernel && screenX >= drawState.clip_xb &&
				    screenX + 8 <= drawState.clip_xe &&
				    screenY >= drawState.clip_yb &&
				    screenY + 8 <= drawState.clip_ye &&
				    screenX >= 0 && screenX + 8 <= 128 &&
				    screenY >= 0 && screenY + 8 <= 128) {
					uint8_t const *src = tileSheet +
						((cell >> 4) * 8 << 6) + ((cell & 15) << 2);
					uint8_t *dst = tileScreen + (screenY << 6) + (screenX >> 1);
					auto mergePair = [](uint8_t pair, uint8_t *out) {
						uint8_t const present =
							(pair & 0x0f ? 0x0f : 0) |
							(pair & 0xf0 ? 0xf0 : 0);
						if (present == 0xff) *out = pair;
						else if (present) *out = (*out & ~present) | pair;
					};
					for (int row = 0; row < 8; ++row, src += 64, dst += 64) {
						if ((screenX & 1) == 0) {
							uint32_t pixels;
							memcpy(&pixels, src, sizeof(pixels));
							// One word store when all eight nibbles are opaque. The
							// subtraction test detects a zero nibble in parallel.
							if (((pixels - 0x11111111u) & ~pixels & 0x88888888u) == 0) {
								memcpy(dst, &pixels, sizeof(pixels));
							} else {
								for (int i = 0; i < 4; ++i)
									mergePair(src[i], dst + i);
							}
						} else {
							// Eight source pixels straddle five destination bytes.
							// Only the high nibble of the first and low nibble of
							// the last belong to this tile.
							mergePair((uint8_t)((src[0] & 0x0f) << 4), dst);
							for (int i = 0; i < 3; ++i)
								mergePair((uint8_t)((src[i] >> 4) |
								                        (src[i + 1] << 4)), dst + i + 1);
							mergePair((uint8_t)(src[3] >> 4), dst + 4);
						}
					}
				} else {
					spr(cell, destX, destY);
				}
			}
		}
	}
}

void Graphics::pal() {
#if defined(FAKE08_GFX_SPRITE_BATCH)
	flushCpuCommands();
#endif
	for (uint8_t c = 0; c < 16; c++) {
		_memory->drawState.drawPaletteMap[c] = c;
		_memory->drawState.screenPaletteMap[c] = c;
	}

	this->palt();
}

void Graphics::pal(uint8_t p) {
#if defined(FAKE08_GFX_SPRITE_BATCH)
	if (p == 0) flushCpuCommands();
#endif
	for (uint8_t c = 0; c < 16; c++) {
		if (p == 0) {
			// Preserve transparency bit when resetting palette mapping
			// But ensure color 0 is transparent by default if it wasn't set
			uint8_t transparencyBit = _memory->drawState.drawPaletteMap[c] & 0x10;
			if (c == 0 && transparencyBit == 0) {
				// Color 0 should be transparent by default
				transparencyBit = 0x10;
			}
			_memory->drawState.drawPaletteMap[c] = c | transparencyBit;
		} else if (p == 1) {
			_memory->drawState.screenPaletteMap[c] = c;
		}
	}
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	if (p == 0) censusMarkRasterState(CensusStateAll);
#endif
}

uint8_t Graphics::pal(uint8_t c0, uint8_t c1, uint8_t p){
	//0-15 alowed
	c0 &= 0x0f;
	uint8_t prev = 0;
	if (p == 0) {
#if defined(FAKE08_GFX_SPRITE_BATCH)
		flushCpuCommands();
#endif
		//for draw palette we have to preserve the transparency bit
		prev = _memory->drawState.drawPaletteMap[c0] & 0xf;
		_memory->drawState.drawPaletteMap[c0] = (_memory->drawState.drawPaletteMap[c0] & 0x10) | (c1 & 0xf);
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
		censusMarkRasterState(CensusStateAll);
#endif
	} else if (p == 1) {
		//0-15, or 127-143 allowed
		prev = _memory->drawState.screenPaletteMap[c0] & 0xf;
		c1 &= 0x8f;
		_memory->drawState.screenPaletteMap[c0] = c1;
	}

	return prev;
}

void Graphics::palt() {
#if defined(FAKE08_GFX_SPRITE_BATCH)
	flushCpuCommands();
#endif
	_memory->drawState.drawPaletteMap[0] |= 1UL << 4;
	for (uint8_t c = 1; c < 16; c++) {
		_memory->drawState.drawPaletteMap[c] &= ~(1UL << 4);
	}
#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusMarkRasterState(CensusStateAll);
#endif
}

bool Graphics::palt(uint8_t c, bool t){
	c = c & 15;
	bool prev = _memory->drawState.drawPaletteMap[c] & 0xf0;
#if defined(FAKE08_GFX_SPRITE_BATCH)
	if (prev != t) flushCpuCommands();
#endif
	if (t) {
		_memory->drawState.drawPaletteMap[c] |= 1UL << 4;
	}
	else {
		_memory->drawState.drawPaletteMap[c] &= ~(1UL << 4);
	}

#if defined(__N64__) && defined(FAKE08_GFX_CMD_CENSUS)
	censusMarkRasterState(CensusStateAll);
#endif

	return prev;
}


std::tuple<uint8_t, uint8_t> Graphics::cursor() {
	return this->cursor(0, 0);
}

std::tuple<uint8_t, uint8_t> Graphics::cursor(int x, int y) {
	std::tuple<uint8_t, uint8_t> prev (_memory->drawState.text_x, _memory->drawState.text_y);

	_memory->drawState.text_x = x;
	_memory->drawState.text_y = y;

	return prev;
}

std::tuple<uint8_t, uint8_t> Graphics::cursor(int x, int y, uint8_t col) {
	color(col);

	return this->cursor(x, y);
}
