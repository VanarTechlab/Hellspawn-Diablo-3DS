#include "hellspawn_prof.h"
/**
 * @file scrollrt.cpp
 *
 * Implementation of functionality for rendering the dungeons, monsters and calling other render routines.
 */
#include "engine/render/scrollrt.h"
#ifdef __NDS__
#include "msg.h" /* NDS-AMISTAD: NetSendCmd */
#include "control/control.hpp" /* NDS-NIVEL: OpenCharPanel */
#endif

#include <cmath>
#include <cstring>
#ifdef __NDS__
#include "tables/playerdat.hpp"
#endif
#include <cstddef>
#include <cstdint>

#ifdef USE_SDL3
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_timer.h>
#else
#include <SDL.h>
#endif

#include <ankerl/unordered_dense.h>

#include "DiabloUI/ui_flags.hpp"
#include "automap.h"
#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-PANT4 */
#include <3ds.h> /* HS3DS-MEDIR */
#include "control/control.hpp"
#include "engine/render/primitive_render.hpp"
#include <algorithm> /* HS3DS-DESCRIPCION */
#include <string> /* HS3DS-UNICO4 */
#include "engine/rectangle.hpp" /* HS3DS-ZOOM14 */
#include <vector> /* HS3DS-ZOOM19 */
#include "engine/palette.h"
namespace devilution {
extern uint64_t HsPerfMiniSum; /* HS3DS-MEDIR (dx.cpp) */
extern bool HsFriendlyReq; /* HS3DS-PAZPVP (events.cpp) */
std::string HsUniqueItemText(); /* HS3DS-UNICO (items.cpp) */
bool HsCropActive(); /* HS3DS-ZOOM7 (dx.cpp) */
bool HsIsOld(); /* HS3DS-OLD16a (dx.cpp) */
int HsCropW();
int HsCropH();
inline Rectangle HsCropRect() /* zona del mundo que se ve arriba */
{
	if (!HsCropActive())
		return { { 0, 0 }, { 640, 384 } };
	return { { (640 - HsCropW()) / 2, (384 - HsCropH()) / 2 }, { HsCropW(), HsCropH() } };
}
}
#endif
#include "controls/control_mode.hpp"
#include "controls/plrctrls.h"
#include "cursor.h"
#include "dead.h"
#include "diablo_msg.hpp"
#include "doom.h"
#include "engine/backbuffer_state.hpp"
#include "engine/displacement.hpp"
#include "engine/dx.h"
#include "engine/point.hpp"
#include "engine/render/clx_render.hpp"
#include "engine/render/dun_render.hpp"
#include "engine/render/light_render.hpp"
#include "engine/render/text_render.hpp"
#include "engine/trn.hpp"
#include "engine/world_tile.hpp"
#include "game_mode.hpp"
#include "gmenu.h"
#include "headless_mode.hpp"
#include "help.h"
#include "hwcursor.hpp"
#include "init.hpp"
#include "inv.h"
#include "levels/dun_tile.hpp"
#include "levels/gendung.h"
#include "levels/tile_properties.hpp"
#include "lighting.h"
#include "lua/lua_event.hpp"
#include "minitext.h"
#include "missiles.h"
#include "nthread.h"
#include "options.h"
#include "panels/charpanel.hpp"
#include "panels/console.hpp"
#include "panels/partypanel.hpp"
#include "panels/quest_log.hpp"
#include "panels/spell_list.hpp"
#include "plrmsg.h"
#include "qol/chatlog.h"
#include "qol/floatingnumbers.h"
#include "qol/itemlabels.h"
#include "qol/monhealthbar.h"
#include "qol/stash.h"
#include "qol/visual_store.h"
#include "qol/xpbar.h"
#include "stores.h"
#include "towners.h"
#include "utils/attributes.h"
#include "utils/display.h"
#include "utils/is_of.hpp"
#include "utils/log.hpp"
#include "utils/sdl_compat.h"
#include "utils/sdl_thread.h"
#include "utils/str_cat.hpp"

#ifndef USE_SDL1
#include "controls/touch/renderers.h"
#endif

#ifdef _DEBUG
#include "debug.h"
#endif

#ifdef DUN_RENDER_STATS
#include "utils/format_int.hpp"
#endif

namespace devilution {

bool NdsTownerTieneMision(int ttype); /* NDS-LUCES (quests.cpp) */

enum OutlineColors : uint8_t {
	OutlineColorsPlayer1 = (PAL16_ORANGE + 7),
	OutlineColorsPlayer2 = (PAL16_YELLOW + 7),
	OutlineColorsPlayer3 = (PAL16_RED + 7),
	OutlineColorsPlayer4 = (PAL16_BLUE + 7),
	OutlineColorsObject = (PAL16_YELLOW + 2),
	OutlineColorsTowner = (PAL16_BEIGE + 6),
	OutlineColorsMonster = (PAL16_RED + 9),
};

bool AutoMapShowItems;

// DevilutionX extension.
extern void DrawControllerModifierHints(const Surface &out);

bool frameflag;

namespace {

constexpr auto RightFrameDisplacement = Displacement { DunFrameWidth, 0 };

[[nodiscard]] DVL_ALWAYS_INLINE bool IsFloor(Point tilePosition)
{
	return !TileHasAny(tilePosition, TileProperties::Solid | TileProperties::BlockMissile);
}

[[nodiscard]] DVL_ALWAYS_INLINE bool IsWall(Point tilePosition)
{
	return !IsFloor(tilePosition) || dSpecial[tilePosition.x][tilePosition.y] != 0;
}

/**
 * @brief Contains all Missile at rendering position
 */
ankerl::unordered_dense::map<WorldTilePosition, std::vector<Missile *>> MissilesAtRenderingTile;

/**
 * @brief Could the missile (at the next game tick) collide? This method is a simplified version of CheckMissileCol (for example without random).
 */
bool CouldMissileCollide(Point tile, bool checkPlayerAndMonster)
{
	if (!InDungeonBounds(tile))
		return true;
	if (checkPlayerAndMonster) {
		if (dMonster[tile.x][tile.y] > 0)
			return true;
		if (dPlayer[tile.x][tile.y] > 0)
			return true;
	}

	return IsMissileBlockedByTile(tile);
}

void UpdateMissilePositionForRendering(Missile &m, int progress)
{
	DisplacementOf<int64_t> velocity = m.position.velocity;
	velocity *= progress;
	velocity /= AnimationInfo::baseValueFraction;
	const Displacement pixelsTravelled = (m.position.traveled + Displacement { static_cast<int>(velocity.deltaX), static_cast<int>(velocity.deltaY) }) >> 16;
	const Displacement tileOffset = pixelsTravelled.screenToMissile();

	// calculate the future missile position
	m.position.tileForRendering = m.position.start + tileOffset;
	m.position.offsetForRendering = pixelsTravelled + tileOffset.worldToScreen();
}

void UpdateMissileRendererData(Missile &m)
{
	m.position.tileForRendering = m.position.tile;
	m.position.offsetForRendering = m.position.offset;

	const MissileMovementDistribution missileMovement = GetMissileData(m._mitype).movementDistribution;
	// don't calculate missile position if they don't move
	if (missileMovement == MissileMovementDistribution::Disabled || m.position.velocity == Displacement {})
		return;

	int progress = ProgressToNextGameTick;
	UpdateMissilePositionForRendering(m, progress);

	// In some cases this calculated position is invalid.
	// For example a missile shouldn't move inside a wall.
	// In this case the game logic don't advance the missile position and removes the missile or shows an explosion animation at the old position.
	// For the animation distribution logic this means we are not allowed to move to a tile where the missile could collide, because this could be a invalid position.

	// If we are still at the current tile, this tile was already checked and is a valid tile
	if (m.position.tileForRendering == m.position.tile)
		return;

	// If no collision can happen at the new tile we can advance
	if (!CouldMissileCollide(m.position.tileForRendering, missileMovement == MissileMovementDistribution::Blockable))
		return;

	// The new tile could be invalid, so don't advance to it.
	// We search the last offset that is in the old (valid) tile.
	// Implementation note: If someone knows the correct math to calculate this without the loop, I would really appreciate it.
	while (m.position.tile != m.position.tileForRendering) {
		progress -= 1;

		if (progress <= 0) {
			m.position.tileForRendering = m.position.tile;
			m.position.offsetForRendering = m.position.offset;
			return;
		}

		UpdateMissilePositionForRendering(m, progress);
	}
}

void UpdateMissilesRendererData()
{
	MissilesAtRenderingTile.clear();

	for (auto &m : Missiles) {
		UpdateMissileRendererData(m);
		MissilesAtRenderingTile[m.position.tileForRendering].push_back(&m);
	}
}

uint32_t lastFpsUpdateInMs;

Rectangle PrevCursorRect;

void BlitCursor(uint8_t *dst, uint32_t dstPitch, uint8_t *src, uint32_t srcPitch, uint32_t srcWidth, uint32_t srcHeight)
{
	for (std::uint32_t i = 0; i < srcHeight; ++i, src += srcPitch, dst += dstPitch) {
		memcpy(dst, src, srcWidth);
	}
}

/**
 * @brief Remove the cursor from the buffer
 */
void UndrawCursor(const Surface &out)
{
	DrawnCursor &cursor = GetDrawnCursor();
	BlitCursor(&out[cursor.rect.position], out.pitch(), cursor.behindBuffer, cursor.rect.size.width, cursor.rect.size.width, cursor.rect.size.height);
	PrevCursorRect = cursor.rect;
}

bool ShouldShowCursor()
{
	if (ControlMode == ControlTypes::KeyboardAndMouse)
		return true;
	if (pcurs == CURSOR_TELEPORT)
		return true;
	if (invflag)
		return true;
	if (CharFlag && MyPlayer->_pStatPts > 0)
		return true;

	return false;
}

/**
 * @brief Blit CL2 sprite, and apply lighting, to the given buffer at the given coordinates
 * @param out Output buffer
 * @param position Target buffer coordinate
 * @param clx CLX frame
 */
#ifdef __NDS__ /* NDS-TRN: color del tipo de monstruo + tabla final (luz, unico, piedra, infravision) */
void NdsDrawTRN2(const Surface &out, Point position, ClxSprite clx, const uint8_t *base, const uint8_t *trn)
{
	if (base == nullptr) {
		if (trn != nullptr)
			ClxDrawTRN(out, position, clx, trn);
		else
			ClxDraw(out, position, clx);
		return;
	}
	uint8_t tbl[256];
	for (int c = 0; c < 256; c++)
		tbl[c] = trn != nullptr ? trn[base[c]] : base[c];
	ClxDrawTRN(out, position, clx, tbl);
}
#endif

inline void ClxDrawLight(const Surface &out, Point position, ClxSprite clx, int lightTableIndex)
{
	if (lightTableIndex != 0) {
		ClxDrawTRN(out, position, clx, LightTables[lightTableIndex].data());
	} else {
		ClxDraw(out, position, clx);
	}
}

/**
 * @brief Blit CL2 sprite, and apply lighting and transparency blending, to the given buffer at the given coordinates
 * @param out Output buffer
 * @param position Target buffer coordinate
 * @param clx CLX frame
 */
inline void ClxDrawLightBlended(const Surface &out, Point position, ClxSprite clx, int lightTableIndex)
{
	if (lightTableIndex != 0) {
		ClxDrawBlendedTRN(out, position, clx, LightTables[lightTableIndex].data());
	} else {
		ClxDrawBlended(out, position, clx);
	}
}

/**
 * @brief Save the content behind the cursor to a temporary buffer, then draw the cursor.
 */
void DrawCursor(const Surface &out)
{
	DrawnCursor &cursor = GetDrawnCursor();
	if (IsHardwareCursor()) {
		SetHardwareCursorVisible(ShouldShowCursor());
		cursor.rect.size = { 0, 0 };
		return;
	}

	if (pcurs <= CURSOR_NONE || !ShouldShowCursor()) {
		cursor.rect.size = { 0, 0 };
		return;
	}

	const Size cursSize = GetInvItemSize(pcurs);
	if (cursSize.width == 0 || cursSize.height == 0) {
		cursor.rect.size = { 0, 0 };
		return;
	}

	constexpr auto Clip = [](int &pos, int &length, int posEnd) {
		if (pos + length <= 0 || pos >= posEnd) {
			pos = 0;
			length = 0;
		} else if (pos < 0) {
			length += pos;
			pos = 0;
		} else if (pos + length > posEnd) {
			length = posEnd - pos;
		}
	};

	// Copy the buffer before the item cursor and its 1px outline are drawn to a temporary buffer.
	const int outlineWidth = !MyPlayer->HoldItem.isEmpty() ? 1 : 0;
	const Displacement offset = !MyPlayer->HoldItem.isEmpty() ? Displacement { cursSize / 2 } : Displacement { 0 };
	const Point cursPosition = MousePosition - offset;

	Rectangle &rect = cursor.rect;
	rect.position.x = cursPosition.x - outlineWidth;
	rect.size.width = cursSize.width + 2 * outlineWidth;
	Clip(rect.position.x, rect.size.width, out.w());

	rect.position.y = cursPosition.y - outlineWidth;
	rect.size.height = cursSize.height + 2 * outlineWidth;
	Clip(rect.position.y, rect.size.height, out.h());

	if (rect.size.width == 0 || rect.size.height == 0)
		return;

	BlitCursor(cursor.behindBuffer, rect.size.width, &out[rect.position], out.pitch(), rect.size.width, rect.size.height);
	DrawSoftwareCursor(out, cursPosition + Displacement { 0, cursSize.height - 1 }, pcurs);
}

/**
 * @brief Render a missile sprite
 * @param out Output buffer
 * @param missile Pointer to Missile struct
 * @param targetBufferPosition Output buffer coordinate
 * @param pre Is the sprite in the background
 */
void DrawMissilePrivate(const Surface &out, const Missile &missile, Point targetBufferPosition, bool pre, int lightTableIndex)
{
	if (missile._miPreFlag != pre || !missile._miDrawFlag)
		return;

	const Point missileRenderPosition { targetBufferPosition + missile.position.offsetForRendering - Displacement { missile._miAnimWidth2, 0 } };
	const ClxSprite sprite = (*missile._miAnimData)[missile._miAnimFrame - 1];
	if (missile._miUniqTrans != 0) {
		ClxDrawTRN(out, missileRenderPosition, sprite, Monsters[missile._misource].uniqueMonsterTRN.get());
	} else if (missile._miLightFlag) {
		ClxDrawLight(out, missileRenderPosition, sprite, lightTableIndex);
	} else {
		ClxDraw(out, missileRenderPosition, sprite);
	}
}

/**
 * @brief Render a missile sprites for a given tile
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 * @param pre Is the sprite in the background
 */
void DrawMissile(const Surface &out, WorldTilePosition tilePosition, Point targetBufferPosition, bool pre, int lightTableIndex)
{
	const auto it = MissilesAtRenderingTile.find(tilePosition);
	if (it == MissilesAtRenderingTile.end()) return;
	for (Missile *missile : it->second) {
		DrawMissilePrivate(out, *missile, targetBufferPosition, pre, lightTableIndex);
	}
}

/**
 * @brief Render a monster sprite
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 * @param monster Monster reference
 */
void DrawMonster(const Surface &out, Point tilePosition, Point targetBufferPosition, const Monster &monster, int lightTableIndex)
{
	if (!monster.animInfo.sprites) {
		Log("Draw Monster \"{}\": NULL Cel Buffer", monster.name());
		return;
	}

	const ClxSprite sprite = monster.animInfo.currentSprite();

#ifdef __NDS__ /* NDS-TRN */
	const uint8_t *ndsBase = monster.type().ndsTrn.get();
	if (!IsTileLit(tilePosition)) {
		NdsDrawTRN2(out, targetBufferPosition, sprite, ndsBase, GetInfravisionTRN());
		return;
	}
#else
	if (!IsTileLit(tilePosition)) {
		ClxDrawTRN(out, targetBufferPosition, sprite, GetInfravisionTRN());
		return;
	}
#endif
	uint8_t *trn = nullptr;
	if (monster.isUnique())
		trn = monster.uniqueMonsterTRN.get();
	if (monster.mode == MonsterMode::Petrified)
		trn = GetStoneTRN();
	if (MyPlayer->_pInfraFlag && lightTableIndex > 8)
		trn = GetInfravisionTRN();
#ifdef __NDS__ /* NDS-TRN */
	if (trn != nullptr)
		NdsDrawTRN2(out, targetBufferPosition, sprite, ndsBase, trn);
	else
		NdsDrawTRN2(out, targetBufferPosition, sprite, ndsBase, lightTableIndex != 0 ? LightTables[lightTableIndex].data() : nullptr);
#else
	if (trn != nullptr)
		ClxDrawTRN(out, targetBufferPosition, sprite, trn);
	else
		ClxDrawLight(out, targetBufferPosition, sprite, lightTableIndex);
#endif
}

/**
 * @brief Helper for rendering a specific player icon (Mana Shield or Reflect)
 */
void DrawPlayerIconHelper(const Surface &out, MissileGraphicID missileGraphicId, Point position, const Player &player, bool infraVision, int lightTableIndex)
{
	const bool lighting = &player != MyPlayer;

	if (player.isWalking())
		position += GetOffsetForWalking(player.AnimInfo, player._pdir);

#ifdef __NDS__
	(void)GetMissileSpriteData(missileGraphicId).LoadGFX(); /* NDS-LAZY */
	if (!GetMissileSpriteData(missileGraphicId).sprites)
		return;
#endif
	position.x -= GetMissileSpriteData(missileGraphicId).animWidth2;

	const ClxSprite sprite = (*GetMissileSpriteData(missileGraphicId).sprites).list()[0];

	if (!lighting) {
		ClxDraw(out, position, sprite);
		return;
	}

	if (infraVision) {
		ClxDrawTRN(out, position, sprite, GetInfravisionTRN());
		return;
	}

	ClxDrawLight(out, position, sprite, lightTableIndex);
}

/**
 * @brief Helper for rendering player icons (Mana Shield and Reflect)
 * @param out Output buffer
 * @param player Player reference
 * @param position Output buffer coordinates
 * @param infraVision Should infravision be applied
 */
void DrawPlayerIcons(const Surface &out, const Player &player, Point position, bool infraVision, int lightTableIndex)
{
	if (player.pManaShield)
		DrawPlayerIconHelper(out, MissileGraphicID::ManaShield, position, player, infraVision, lightTableIndex);
	if (player.wReflections > 0)
		DrawPlayerIconHelper(out, MissileGraphicID::Reflect, position + Displacement { 0, 16 }, player, infraVision, lightTableIndex);
}

uint8_t GetPlayerOutlineColor(int id)
{
	static constexpr uint8_t PlayerOutlineColors[] = {
		OutlineColorsPlayer1,
		OutlineColorsPlayer2,
		OutlineColorsPlayer3,
		OutlineColorsPlayer4,
	};

	if (id < 0 || id >= static_cast<int>(SDL_arraysize(PlayerOutlineColors)))
		return OutlineColorsPlayer1;

	return PlayerOutlineColors[id];
}

/**
 * @brief Render a player sprite
 * @param out Output buffer
 * @param player Player reference
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 */
void DrawPlayer(const Surface &out, const Player &player, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	if (!IsTileLit(tilePosition) && !MyPlayer->_pInfraFlag && !MyPlayer->isOnArenaLevel() && leveltype != DTYPE_TOWN) {
		return;
	}

	const ClxSprite sprite = player.currentSprite();
	const Point spriteBufferPosition = targetBufferPosition + player.getRenderingOffset(sprite);

	if (&player == PlayerUnderCursor)
		ClxDrawOutlineSkipColorZero(out, GetPlayerOutlineColor(player.getId()), spriteBufferPosition, sprite);

	if (&player == MyPlayer && IsNoneOf(leveltype, DTYPE_NEST, DTYPE_CRYPT)) {
		ClxDraw(out, spriteBufferPosition, sprite);
		DrawPlayerIcons(out, player, targetBufferPosition, /*infraVision=*/false, lightTableIndex);
		return;
	}

	if (!IsTileLit(tilePosition) || ((MyPlayer->_pInfraFlag || MyPlayer->isOnArenaLevel()) && lightTableIndex > 8)) {
		ClxDrawTRN(out, spriteBufferPosition, sprite, GetInfravisionTRN());
		DrawPlayerIcons(out, player, targetBufferPosition, /*infraVision=*/true, lightTableIndex);
		return;
	}

	lightTableIndex = std::max(lightTableIndex - 5, 0);
	ClxDrawLight(out, spriteBufferPosition, sprite, lightTableIndex);
	DrawPlayerIcons(out, player, targetBufferPosition, /*infraVision=*/false, lightTableIndex);
}

/**
 * @brief Render a player sprite
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 */
void DrawDeadPlayer(const Surface &out, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	dFlags[tilePosition.x][tilePosition.y] &= ~DungeonFlag::DeadPlayer;

	for (const Player &player : Players) {
		if (player.plractive && player.hasNoLife() && player.isOnActiveLevel() && player.position.tile == tilePosition) {
			dFlags[tilePosition.x][tilePosition.y] |= DungeonFlag::DeadPlayer;
			const Point playerRenderPosition { targetBufferPosition };
			DrawPlayer(out, player, tilePosition, playerRenderPosition, lightTableIndex);
		}
	}
}

/**
 * @brief Render an object sprite
 * @param out Output buffer
 * @param objectToDraw Dungeone object to draw
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 * @param pre Is the sprite in the background
 */
void DrawObject(const Surface &out, const Object &objectToDraw, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	const ClxSprite sprite = objectToDraw.currentSprite();

	const Point screenPosition = targetBufferPosition + objectToDraw.getRenderingOffset(sprite, tilePosition);

	if (&objectToDraw == ObjectUnderCursor) {
		ClxDrawOutlineSkipColorZero(out, OutlineColorsObject, screenPosition, sprite);
	}
	if (objectToDraw.applyLighting) {
		ClxDrawLight(out, screenPosition, sprite, lightTableIndex);
	} else {
		ClxDraw(out, screenPosition, sprite);
	}
}

static void DrawDungeon(const Surface & /*out*/, const Lightmap & /*lightmap*/, Point /*tilePosition*/, Point /*targetBufferPosition*/);

/**
 * @brief Render a cell
 * @param out Target buffer
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinates
 */
void DrawCell(const Surface &out, const Lightmap lightmap, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	const uint16_t levelPieceId = dPiece[tilePosition.x][tilePosition.y];
	const MICROS *pMap = &DPieceMicros[levelPieceId];

	const uint8_t *tbl = LightTables[lightTableIndex].data();
	const uint8_t *foliageTbl = tbl;
#ifdef _DEBUG
	int walkpathIdx = -1;
	Point originalTargetBufferPosition;
	if (DebugPath) {
		walkpathIdx = MyPlayer->GetPositionPathIndex(tilePosition);
		if (walkpathIdx != -1) {
			originalTargetBufferPosition = targetBufferPosition;
			tbl = GetPauseTRN();
		}
	}
#endif

	bool transparency = TileHasAny(tilePosition, TileProperties::Transparent) && TransList[dTransVal[tilePosition.x][tilePosition.y]];
#ifdef _DEBUG
	if ((SDL_GetModState() & SDL_KMOD_ALT) != 0) {
		transparency = false;
	}
#endif

	const auto getFirstTileMaskLeft = [=](TileType tile) -> MaskType {
		if (transparency) {
			switch (tile) {
			case TileType::LeftTrapezoid:
			case TileType::TransparentSquare:
				return TileHasAny(tilePosition, TileProperties::TransparentLeft)
				    ? MaskType::Left
				    : MaskType::Solid;
			case TileType::LeftTriangle:
				return MaskType::Solid;
			default:
				return MaskType::Transparent;
			}
		}
		return MaskType::Solid;
	};

	const auto getFirstTileMaskRight = [=](TileType tile) -> MaskType {
		if (transparency) {
			switch (tile) {
			case TileType::RightTrapezoid:
			case TileType::TransparentSquare:
				return TileHasAny(tilePosition, TileProperties::TransparentRight)
				    ? MaskType::Right
				    : MaskType::Solid;
			case TileType::RightTriangle:
				return MaskType::Solid;
			default:
				return MaskType::Transparent;
			}
		}
		return MaskType::Solid;
	};

	// Create a special lightmap buffer to bleed light up walls
	uint8_t lightmapBuffer[TILE_WIDTH * TILE_HEIGHT];
	const Lightmap bleedLightmap = Lightmap::bleedUp(*GetOptions().Graphics.perPixelLighting, lightmap, targetBufferPosition, lightmapBuffer);

	// If the first micro tile is a floor tile, it may be followed
	// by foliage which should be rendered now.
	const bool isFloor = IsFloor(tilePosition);
	if (const LevelCelBlock levelCelBlock { pMap->mt[0] }; levelCelBlock.hasValue()) {
		const TileType tileType = levelCelBlock.type();
		if (!isFloor || tileType == TileType::TransparentSquare) {
			if (isFloor && tileType == TileType::TransparentSquare) {
				RenderTileFoliage(out, bleedLightmap, targetBufferPosition,
				    pDungeonCels.get(), levelCelBlock, foliageTbl);
			} else {
				RenderTile(out, bleedLightmap, targetBufferPosition,
				    pDungeonCels.get(), levelCelBlock, getFirstTileMaskLeft(tileType), tbl);
			}
		}
	}
	if (const LevelCelBlock levelCelBlock { pMap->mt[1] }; levelCelBlock.hasValue()) {
		const TileType tileType = levelCelBlock.type();
		if (!isFloor || tileType == TileType::TransparentSquare) {
			if (isFloor && tileType == TileType::TransparentSquare) {
				RenderTileFoliage(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement,
				    pDungeonCels.get(), levelCelBlock, foliageTbl);
			} else {
				RenderTile(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement,
				    pDungeonCels.get(), levelCelBlock, getFirstTileMaskRight(tileType), tbl);
			}
		}
	}
	targetBufferPosition.y -= TILE_HEIGHT;

	for (uint_fast8_t i = 2, n = MicroTileLen; i < n; i += 2) {
		{
			const LevelCelBlock levelCelBlock { pMap->mt[i] };
			if (levelCelBlock.hasValue()) {
				RenderTile(out, bleedLightmap, targetBufferPosition,
				    pDungeonCels.get(), levelCelBlock,
				    transparency ? MaskType::Transparent : MaskType::Solid, foliageTbl);
			}
		}
		{
			const LevelCelBlock levelCelBlock { pMap->mt[i + 1] };
			if (levelCelBlock.hasValue()) {
				RenderTile(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement,
				    pDungeonCels.get(), levelCelBlock,
				    transparency ? MaskType::Transparent : MaskType::Solid, foliageTbl);
			}
		}
		targetBufferPosition.y -= TILE_HEIGHT;
	}

#ifdef _DEBUG
	if (DebugPath && walkpathIdx != -1) {
		DrawString(out, StrCat(walkpathIdx),
		    Rectangle(originalTargetBufferPosition + Displacement { 0, -TILE_HEIGHT }, Size { TILE_WIDTH, TILE_HEIGHT }),
		    TextRenderOptions {
		        .flags = UiFlags::AlignCenter | UiFlags::VerticalCenter
		            | (IsTileSolid(tilePosition) ? UiFlags::ColorYellow : UiFlags::ColorWhite) });
	}
#endif
}

/**
 * @brief Render a floor tile.
 * @param out Target buffer
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinate
 */
void DrawFloorTile(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition)
{
	const int lightTableIndex = dLight[tilePosition.x][tilePosition.y];

	const uint8_t *tbl = LightTables[lightTableIndex].data();
#ifdef _DEBUG
	if (DebugPath && MyPlayer->GetPositionPathIndex(tilePosition) != -1)
		tbl = GetPauseTRN();
#endif

	const uint16_t levelPieceId = dPiece[tilePosition.x][tilePosition.y];
	{
		const LevelCelBlock levelCelBlock { DPieceMicros[levelPieceId].mt[0] };
		if (levelCelBlock.hasValue()) {
			RenderTileFrame(out, lightmap, targetBufferPosition, TileType::LeftTriangle,
			    GetDunFrame(pDungeonCels.get(), levelCelBlock.frame()), DunFrameTriangleHeight, MaskType::Solid, tbl);
		}
	}
	{
		const LevelCelBlock levelCelBlock { DPieceMicros[levelPieceId].mt[1] };
		if (levelCelBlock.hasValue()) {
			RenderTileFrame(out, lightmap, targetBufferPosition + RightFrameDisplacement, TileType::RightTriangle,
			    GetDunFrame(pDungeonCels.get(), levelCelBlock.frame()), DunFrameTriangleHeight, MaskType::Solid, tbl);
		}
	}
}

/**
 * @brief Draw item for a given tile
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 * @param pre Is the sprite in the background
 */
void DrawItem(const Surface &out, int8_t itemIndex, Point targetBufferPosition, int lightTableIndex)
{
	const Item &item = Items[itemIndex];
	const ClxSprite sprite = item.AnimInfo.currentSprite();
	const Point position = targetBufferPosition + item.getRenderingOffset(sprite);
	if (!IsPlayerInStore() && (itemIndex == pcursitem || AutoMapShowItems)) {
		ClxDrawOutlineSkipColorZero(out, GetOutlineColor(item, false), position, sprite);
	}
	ClxDrawLight(out, position, sprite, lightTableIndex);
	if (item.AnimInfo.isLastFrame() || item._iCurs == ICURS_MAGIC_ROCK)
		AddItemToLabelQueue(itemIndex, position);
}

/**
 * @brief Check if and how a monster should be rendered
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 */
void DrawMonsterHelper(const Surface &out, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	int mi = dMonster[tilePosition.x][tilePosition.y];

	mi = std::abs(mi) - 1;

	if (leveltype == DTYPE_TOWN) {
		auto &towner = Towners[mi];
		const Point position = targetBufferPosition + towner.getRenderingOffset();
		const ClxSprite sprite = towner.currentSprite();
		if (mi == pcursmonst) {
			ClxDrawOutlineSkipColorZero(out, OutlineColorsTowner, position, sprite);
		}
		ClxDraw(out, position, sprite);
		if (NdsTownerTieneMision(static_cast<int>(towner._ttype))) { /* NDS-LUCES: "!" de mision */
			DrawString(out, "!", Rectangle { Point { position.x, position.y - sprite.height() - 6 }, Size { sprite.width(), 26 } },
			    { .flags = UiFlags::AlignCenter | UiFlags::ColorGold | UiFlags::FontSize24 });
		}
		return;
	}

	if (!IsTileLit(tilePosition) && !(MyPlayer->_pInfraFlag && IsFloor(tilePosition))) {
		return;
	}

	if (static_cast<size_t>(mi) >= MaxMonsters) {
		Log("Draw Monster: tried to draw illegal monster {}", mi);
		return;
	}

	const auto &monster = Monsters[mi];
	if ((monster.flags & MFLAG_HIDDEN) != 0) {
		return;
	}

	const ClxSprite sprite = monster.animInfo.currentSprite();
	const Displacement offset = monster.getRenderingOffset(sprite);

	const Point monsterRenderPosition = targetBufferPosition + offset;
	if (mi == pcursmonst) {
		ClxDrawOutlineSkipColorZero(out, OutlineColorsMonster, monsterRenderPosition, sprite);
	}
	DrawMonster(out, tilePosition, monsterRenderPosition, monster, lightTableIndex);
}

/**
 * @brief Render object sprites
 * @param out Target buffer
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinates
 */
void DrawDungeon(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition)
{
	assert(InDungeonBounds(tilePosition));
	const int lightTableIndex = dLight[tilePosition.x][tilePosition.y];

	DrawCell(out, lightmap, tilePosition, targetBufferPosition, lightTableIndex);

	const int8_t bDead = dCorpse[tilePosition.x][tilePosition.y];
	const int8_t bMap = dTransVal[tilePosition.x][tilePosition.y];

#ifdef _DEBUG
	if (DebugVision && IsTileLit(tilePosition)) {
		ClxDraw(out, targetBufferPosition, (*pSquareCel)[0]);
	}
#endif

	if (MissilePreFlag) {
		DrawMissile(out, tilePosition, targetBufferPosition, true, lightTableIndex);
	}

	if (lightTableIndex < LightsMax && bDead != 0) {
		const Corpse &corpse = Corpses[(bDead & 0x1F) - 1];
		const Point position { targetBufferPosition.x - CalculateSpriteTileCenterX(corpse.width), targetBufferPosition.y };
		const ClxSprite sprite = corpse.spritesForDirection(static_cast<Direction>((bDead >> 5) & 7))[corpse.frame];
#ifdef __NDS__ /* NDS-TRN */
		if (corpse.translationPaletteIndex != 0) {
			const uint8_t *trn = Monsters[corpse.translationPaletteIndex - 1].uniqueMonsterTRN.get();
			NdsDrawTRN2(out, position, sprite, corpse.ndsTrn, trn);
		} else {
			NdsDrawTRN2(out, position, sprite, corpse.ndsTrn, lightTableIndex != 0 ? LightTables[lightTableIndex].data() : nullptr);
		}
#else
		if (corpse.translationPaletteIndex != 0) {
			const uint8_t *trn = Monsters[corpse.translationPaletteIndex - 1].uniqueMonsterTRN.get();
			ClxDrawTRN(out, position, sprite, trn);
		} else {
			ClxDrawLight(out, position, sprite, lightTableIndex);
		}
#endif
	}

	const int8_t bItem = dItem[tilePosition.x][tilePosition.y];
	const Object *object = lightTableIndex < LightsMax
	    ? FindObjectAtPosition(tilePosition)
	    : nullptr;
	if (object != nullptr && object->_oPreFlag) {
		DrawObject(out, *object, tilePosition, targetBufferPosition, lightTableIndex);
	}
	if (bItem > 0 && !Items[bItem - 1]._iPostDraw) {
		DrawItem(out, static_cast<int8_t>(bItem - 1), targetBufferPosition, lightTableIndex);
	}

	if (TileContainsDeadPlayer(tilePosition)) {
		DrawDeadPlayer(out, tilePosition, targetBufferPosition, lightTableIndex);
	}
	Player *player = PlayerAtPosition(tilePosition);
	if (player != nullptr) {
		const uint8_t pid = player->getId();
		assert(pid < MAX_PLRS);
		int playerId = static_cast<int>(pid) + 1;
		// If sprite is moving southwards or east, we want to draw it offset from the tile it's moving to, so we need negative ID
		// This respests the order that tiles are drawn. By using the negative id, we ensure that the sprite is drawn with priority
		if (player->_pmode == PM_WALK_SOUTHWARDS || (player->_pmode == PM_WALK_SIDEWAYS && player->_pdir == Direction::East))
			playerId = -playerId;
		if (dPlayer[tilePosition.x][tilePosition.y] == playerId) {
			auto tempTilePosition = tilePosition;
			auto tempTargetBufferPosition = targetBufferPosition;

			// Offset the sprite to the tile it's moving from
			if (player->_pmode == PM_WALK_SOUTHWARDS) {
				switch (player->_pdir) {
				case Direction::SouthWest:
					tempTargetBufferPosition += { TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
					break;
				case Direction::South:
					tempTargetBufferPosition += { 0, -TILE_HEIGHT };
					break;
				case Direction::SouthEast:
					tempTargetBufferPosition += { -TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
					break;
				default:
					DVL_UNREACHABLE();
				}
				tempTilePosition += Opposite(player->_pdir);
			} else if (player->_pmode == PM_WALK_SIDEWAYS && player->_pdir == Direction::East) {
				tempTargetBufferPosition += { -TILE_WIDTH, 0 };
				tempTilePosition += Opposite(player->_pdir);
			}
			DrawPlayer(out, *player, tempTilePosition, tempTargetBufferPosition, lightTableIndex);
		}
	}

	Monster *monster = FindMonsterAtPosition(tilePosition);
	if (monster != nullptr) {
		auto mid = monster->getId();
		assert(mid < MaxMonsters);
		int monsterId = static_cast<int>(mid) + 1;
		// If sprite is moving southwards or east, we want to draw it offset from the tile it's moving to, so we need negative ID
		// This respests the order that tiles are drawn. By using the negative id, we ensure that the sprite is drawn with priority
		if (monster->mode == MonsterMode::MoveSouthwards || (monster->mode == MonsterMode::MoveSideways && monster->direction == Direction::East))
			monsterId = -monsterId;
		if (dMonster[tilePosition.x][tilePosition.y] == monsterId) {
			auto tempTilePosition = tilePosition;
			auto tempTargetBufferPosition = targetBufferPosition;

			// Offset the sprite to the tile it's moving from
			if (monster->mode == MonsterMode::MoveSouthwards) {
				switch (monster->direction) {
				case Direction::SouthWest:
					tempTargetBufferPosition += { TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
					break;
				case Direction::South:
					tempTargetBufferPosition += { 0, -TILE_HEIGHT };
					break;
				case Direction::SouthEast:
					tempTargetBufferPosition += { -TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
					break;
				default:
					DVL_UNREACHABLE();
				}
				tempTilePosition += Opposite(monster->direction);
			} else if (monster->mode == MonsterMode::MoveSideways && monster->direction == Direction::East) {
				tempTargetBufferPosition += { -TILE_WIDTH, 0 };
				tempTilePosition += Opposite(monster->direction);
			}
			DrawMonsterHelper(out, tempTilePosition, tempTargetBufferPosition, lightTableIndex);
		}
	}

	DrawMissile(out, tilePosition, targetBufferPosition, false, lightTableIndex);

	if (object != nullptr && !object->_oPreFlag) {
		DrawObject(out, *object, tilePosition, targetBufferPosition, lightTableIndex);
	}
	if (bItem > 0 && Items[bItem - 1]._iPostDraw) {
		DrawItem(out, static_cast<int8_t>(bItem - 1), targetBufferPosition, lightTableIndex);
	}

	if (leveltype != DTYPE_TOWN) {
		const bool perPixelLighting = *GetOptions().Graphics.perPixelLighting;
		const int8_t bArch = dSpecial[tilePosition.x][tilePosition.y] - 1;
		if (bArch >= 0) {
			bool transparency = TransList[bMap];
#ifdef _DEBUG
			// Turn transparency off here for debugging
			transparency = transparency && (SDL_GetModState() & SDL_KMOD_ALT) == 0;
#endif
			if (perPixelLighting) {
				// Create a special lightmap buffer to bleed light up walls
				uint8_t lightmapBuffer[TILE_WIDTH * TILE_HEIGHT];
				const Lightmap bleedLightmap = Lightmap::bleedUp(*GetOptions().Graphics.perPixelLighting, lightmap, targetBufferPosition, lightmapBuffer);

				if (transparency)
					ClxDrawBlendedWithLightmap(out, targetBufferPosition, (*pSpecialCels)[bArch], bleedLightmap);
				else
					ClxDrawWithLightmap(out, targetBufferPosition, (*pSpecialCels)[bArch], bleedLightmap);
			} else if (transparency) {
				ClxDrawLightBlended(out, targetBufferPosition, (*pSpecialCels)[bArch], lightTableIndex);
			} else {
				ClxDrawLight(out, targetBufferPosition, (*pSpecialCels)[bArch], lightTableIndex);
			}
		}
	} else {
		// Tree leaves should always cover player when entering or leaving the tile,
		// So delay the rendering until after the next row is being drawn.
		// This could probably have been better solved by sprites in screen space.
		if (tilePosition.x > 0 && tilePosition.y > 0 && targetBufferPosition.y > TILE_HEIGHT) {
			const int8_t bArch = dSpecial[tilePosition.x - 1][tilePosition.y - 1] - 1;
			if (bArch >= 0)
				ClxDraw(out, targetBufferPosition + Displacement { 0, -TILE_HEIGHT }, (*pSpecialCels)[bArch]);
		}
	}
}

/**
 * @brief Render a row of tiles
 * @param out Buffer to render to
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinates
 * @param rows Number of rows
 * @param columns Tile in a row
 */
void DrawFloor(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition, int rows, int columns)
{
	for (int i = 0; i < rows; i++) {
		for (int j = 0; j < columns; j++, tilePosition += Direction::East, targetBufferPosition.x += TILE_WIDTH) {
			if (!InDungeonBounds(tilePosition))
				continue;
			if (IsFloor(tilePosition)) {
				DrawFloorTile(out, lightmap, tilePosition, targetBufferPosition);
			}
		}
		// Return to start of row
		tilePosition += Displacement(Direction::West) * columns;
		targetBufferPosition.x -= columns * TILE_WIDTH;

		// Jump to next row
		targetBufferPosition.y += TILE_HEIGHT / 2;
		if ((i & 1) != 0) {
			tilePosition.x++;
			columns--;
			targetBufferPosition.x += TILE_WIDTH / 2;
		} else {
			tilePosition.y++;
			columns++;
			targetBufferPosition.x -= TILE_WIDTH / 2;
		}
	}
}

/**
 * @brief Renders the floor tiles
 * @param out Output buffer
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Buffer coordinates
 * @param rows Number of rows
 * @param columns Tile in a row
 */
void DrawTileContent(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition, int rows, int columns)
{
	// Keep evaluating until MicroTiles can't affect screen
	rows += MicroTileLen;

#ifdef _DEBUG
	DebugCoordsMap.reserve(rows * columns);
#endif

	for (int i = 0; i < rows; i++) {
		bool skip = false;
		for (int j = 0; j < columns; j++) {
			if (InDungeonBounds(tilePosition)) {
				bool skipNext = false;
#ifdef _DEBUG
				DebugCoordsMap[tilePosition.x + (tilePosition.y * MAXDUNX)] = targetBufferPosition;
#endif
				if (tilePosition.x + 1 < MAXDUNX && tilePosition.y - 1 >= 0 && targetBufferPosition.x + TILE_WIDTH <= gnScreenWidth) {
					// Render objects behind walls first to prevent sprites, that are moving
					// between tiles, from poking through the walls as they exceed the tile bounds.
					// A proper fix for this would probably be to layout the scene and render by
					// sprite screen position rather than tile position.
					if (IsWall(tilePosition) && (IsWall(tilePosition + Displacement { 1, 0 }) || (tilePosition.x > 0 && IsWall(tilePosition + Displacement { -1, 0 })))) { // Part of a wall aligned on the x-axis
						if (IsTileNotSolid(tilePosition + Displacement { 1, -1 }) && IsTileNotSolid(tilePosition + Displacement { 0, -1 })) {                              // Has walkable area behind it
							DrawDungeon(out, lightmap, tilePosition + Direction::East, { targetBufferPosition.x + TILE_WIDTH, targetBufferPosition.y });
							skipNext = true;
						}
					}
				}
				if (!skip) {
					DrawDungeon(out, lightmap, tilePosition, targetBufferPosition);
				}
				skip = skipNext;
			}
			tilePosition += Direction::East;
			targetBufferPosition.x += TILE_WIDTH;
		}
		// Return to start of row
		tilePosition += Displacement(Direction::West) * columns;
		targetBufferPosition.x -= columns * TILE_WIDTH;

		// Jump to next row
		targetBufferPosition.y += TILE_HEIGHT / 2;
		if ((i & 1) != 0) {
			tilePosition.x++;
			columns--;
			targetBufferPosition.x += TILE_WIDTH / 2;
		} else {
			tilePosition.y++;
			columns++;
			targetBufferPosition.x -= TILE_WIDTH / 2;
		}
	}
}

void DrawDirtTile(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition)
{
	// This should be the *top-left* of the 2×2 dirt pattern in the actual dungeon.
	// You might need to tweak these to where your dirt patch actually lives.
	constexpr Point base { 0, 0 };

	// Decide which of the 4 tiles of the 2×2 block to use,
	// based on where this OOB tile is in the world grid.
	const int ox = (tilePosition.x & 1); // 0 or 1
	const int oy = (tilePosition.y & 1); // 0 or 1

	Point sample {
		base.x + ox,
		base.y + oy,
	};

	// Safety: clamp in case tilePosition is wildly outside and base+offset ever escapes
	sample.x = std::clamp(sample.x, 0, MAXDUNX - 1);
	sample.y = std::clamp(sample.y, 0, MAXDUNY - 1);

	if (!InDungeonBounds(sample) || dPiece[sample.x][sample.y] == 0) {
		// Failsafe: if our sample somehow isn't valid, fall back to black
		world_draw_black_tile(out, targetBufferPosition.x, targetBufferPosition.y);
		return;
	}

	const int lightTableIndex = dLight[sample.x][sample.y];

	// Let the normal dungeon tile renderer compose the full tile
	DrawCell(out, lightmap, sample, targetBufferPosition, lightTableIndex);
}

/**
 * @brief Render a row of tiles
 * @param out Buffer to render to
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinates
 * @param rows Number of rows
 * @param columns Tile in a row
 */
void DrawOOB(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition, int rows, int columns)
{
	for (int i = 0; i < rows + 5; i++) { // 5 extra rows needed to make sure everything gets rendered at the bottom half of the screen
		for (int j = 0; j < columns; j++, tilePosition += Direction::East, targetBufferPosition.x += TILE_WIDTH) {
			if (!InDungeonBounds(tilePosition)) {
				if (leveltype == DTYPE_TOWN) {
					world_draw_black_tile(out, targetBufferPosition.x, targetBufferPosition.y);
				} else {
					DrawDirtTile(out, lightmap, tilePosition, targetBufferPosition);
				}
			}
		}
		// Return to start of row
		tilePosition += Displacement(Direction::West) * columns;
		targetBufferPosition.x -= columns * TILE_WIDTH;

		// Jump to next row
		targetBufferPosition.y += TILE_HEIGHT / 2;
		if ((i & 1) != 0) {
			tilePosition.x++;
			columns--;
			targetBufferPosition.x += TILE_WIDTH / 2;
		} else {
			tilePosition.y++;
			columns++;
			targetBufferPosition.x -= TILE_WIDTH / 2;
		}
	}
}

/**
 * @brief Scale up the top left part of the buffer 2x.
 */
void Zoom(const Surface &out)
{
	int viewportWidth = out.w();
	int viewportOffsetX = 0;
	if (CanPanelsCoverView()) {
		if (IsLeftPanelOpen()) {
			viewportWidth -= SidePanelSize.width;
			viewportOffsetX = SidePanelSize.width;
		} else if (IsRightPanelOpen()) {
			viewportWidth -= SidePanelSize.width;
		}
	}

	// We round to even for the source width and height.
	// If the width / height was odd, we copy just one extra pixel / row later on.
	const int srcWidth = (viewportWidth + 1) / 2;
	const int doubleableWidth = viewportWidth / 2;
	const int srcHeight = (out.h() + 1) / 2;
	const int doubleableHeight = out.h() / 2;

	uint8_t *src = out.at(srcWidth - 1, srcHeight - 1);
	uint8_t *dst = out.at(viewportOffsetX + viewportWidth - 1, out.h() - 1);
	const bool oddViewportWidth = (viewportWidth % 2) == 1;

	for (int hgt = 0; hgt < doubleableHeight; hgt++) {
		// Double the pixels in the line.
		for (int i = 0; i < doubleableWidth; i++) {
			*dst-- = *src;
			*dst-- = *src;
			--src;
		}

		// Copy a single extra pixel if the output width is odd.
		if (oddViewportWidth) {
			*dst-- = *src;
			--src;
		}

		// Skip the rest of the source line.
		src -= (out.pitch() - srcWidth);

		// Double the line.
		memcpy(dst - out.pitch() + 1, dst + 1, viewportWidth);

		// Skip the rest of the destination line.
		dst -= 2 * out.pitch() - viewportWidth;
	}
	if ((out.h() % 2) == 1) {
		memcpy(dst - out.pitch() + 1, dst + 1, viewportWidth);
	}
}

Displacement tileOffset;
Displacement tileShift;
int tileColumns;
int tileRows;

void CalcFirstTilePosition(Point &position, Displacement &offset)
{
	// Adjust by player offset and tile grid alignment
	const Player &myPlayer = *MyPlayer;
	offset = tileOffset;
	if (myPlayer.isWalking())
		offset += GetOffsetForWalking(myPlayer.AnimInfo, myPlayer._pdir, true);

	position += tileShift;

	// Skip rendering parts covered by the panels
	if (CanPanelsCoverView() && (IsLeftPanelOpen() || IsRightPanelOpen())) {
		const int multiplier = (*GetOptions().Graphics.zoom) ? 1 : 2;
		position += Displacement(Direction::East) * multiplier;
		offset.deltaX += -TILE_WIDTH * multiplier / 2 / 2;

		if (IsLeftPanelOpen() && !*GetOptions().Graphics.zoom) {
			offset.deltaX += SidePanelSize.width;
			// SidePanelSize.width accounted for in Zoom()
		}
	}

	// Draw areas moving in and out of the screen
	if (myPlayer.isWalking()) {
		switch (myPlayer._pdir) {
		case Direction::North:
		case Direction::NorthEast:
			offset.deltaY -= TILE_HEIGHT;
			position += Direction::North;
			break;
		case Direction::SouthWest:
		case Direction::West:
			offset.deltaX -= TILE_WIDTH;
			position += Direction::West;
			break;
		case Direction::NorthWest:
			offset.deltaX -= TILE_WIDTH / 2;
			offset.deltaY -= TILE_HEIGHT / 2;
			position += Direction::NorthWest;
		default:
			break;
		}
	}
}

/**
 * @brief Configure render and process screen rows
 * @param fullOut Buffer to render to
 * @param position First tile of view in dPiece coordinate
 * @param offset Amount to offset the rendering in screen space
 */
void DrawGame(const Surface &fullOut, Point position, Displacement offset)
{
	// Limit rendering to the view area
	const Surface &out = !*GetOptions().Graphics.zoom
	    ? fullOut.subregionY(0, gnViewportHeight)
	    : fullOut.subregionY(0, (gnViewportHeight + 1) / 2);

	int columns = tileColumns;
	int rows = tileRows;

	// Skip rendering parts covered by the panels
	if (CanPanelsCoverView() && (IsLeftPanelOpen() || IsRightPanelOpen())) {
		columns -= (*GetOptions().Graphics.zoom) ? 2 : 4;
	}

	UpdateMissilesRendererData();

	// Draw areas moving in and out of the screen
	if (MyPlayer->isWalking()) {
		switch (MyPlayer->_pdir) {
		case Direction::NoDirection:
			break;
		case Direction::North:
		case Direction::South:
			rows += 2;
			break;
		case Direction::NorthEast:
			columns++;
			rows += 2;
			break;
		case Direction::East:
		case Direction::West:
			columns++;
			break;
		case Direction::SouthEast:
		case Direction::SouthWest:
		case Direction::NorthWest:
			columns++;
			rows++;
			break;
		}
	}

#ifdef DUN_RENDER_STATS
	DunRenderStats.clear();
#endif

#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-OLD16: modelos viejos, pintar solo el recuadro que se ve */
#ifndef HS3DS_RECORTE
#define HS3DS_RECORTE 1
#endif
	const bool hsRecorte = HS3DS_RECORTE && HsIsOld() && HsCropActive()
	    && !*GetOptions().Graphics.perPixelLighting && !*GetOptions().Graphics.zoom;
	const Rectangle hsRc = HsCropRect();
	const Surface hsOut = hsRecorte ? out.subregion(hsRc.position.x, hsRc.position.y, hsRc.size.width, hsRc.size.height) : out;
	if (hsRecorte) /* el origen pasa a la esquina del recuadro: todo queda en el mismo sitio */
		offset -= Displacement { hsRc.position.x, hsRc.position.y };
#else
	const Surface &hsOut = out;
#endif
	Lightmap lightmap = Lightmap::build(*GetOptions().Graphics.perPixelLighting, position, Point {} + offset,
	    gnScreenWidth, gnViewportHeight, rows, columns,
	    hsOut.at(0, 0), hsOut.pitch(), LightTables, FullyLitLightTable, FullyDarkLightTable,
	    dLight, MicroTileLen);

	DrawFloor(hsOut, lightmap, position, Point {} + offset, rows, columns);
	DrawTileContent(hsOut, lightmap, position, Point {} + offset, rows, columns);
	DrawOOB(hsOut, lightmap, position, Point {} + offset, rows, columns);

	if (*GetOptions().Graphics.zoom) {
		Zoom(fullOut.subregionY(0, gnViewportHeight));
	}

#ifdef DUN_RENDER_STATS
	std::vector<std::pair<DunRenderType, size_t>> sortedStats(DunRenderStats.begin(), DunRenderStats.end());
	c_sort(sortedStats, [](const std::pair<DunRenderType, size_t> &a, const std::pair<DunRenderType, size_t> &b) {
		return a.first.maskType == b.first.maskType
		    ? static_cast<uint8_t>(a.first.tileType) < static_cast<uint8_t>(b.first.tileType)
		    : static_cast<uint8_t>(a.first.maskType) < static_cast<uint8_t>(b.first.maskType);
	});
	Point pos { 100, 20 };
	for (size_t i = 0; i < sortedStats.size(); ++i) {
		const auto &stat = sortedStats[i];
		DrawString(out, StrCat(i, "."), Rectangle(pos, Size { 20, 16 }), { .flags = UiFlags::AlignRight });
		DrawString(out, MaskTypeToString(stat.first.maskType), { pos.x + 24, pos.y });
		DrawString(out, TileTypeToString(stat.first.tileType), { pos.x + 184, pos.y });
		DrawString(out, FormatInteger(stat.second), Rectangle({ pos.x + 354, pos.y }, Size(40, 16)), { .flags = UiFlags::AlignRight });
		pos.y += 16;
	}
#endif
}

/**
 * @brief Start rendering of screen, town variation
 * @param out Buffer to render to
 * @param startPosition Center of view in dPiece coordinates
 */
#ifdef __NDS__ /* NDS-CHECK */
extern "C" void nds_lua_check(unsigned code);
#else /* NDS-CHECK */
#define nds_lua_check(c) ((void)0)
#endif /* NDS-CHECK */
#ifdef __NDS__ /* NDS-UI */
} // namespace (se cierra un momento para declarar funciones externas)
extern "C" void nds_ui_frame(const unsigned char *pixels, int pitch, int mode);
bool NdsStoreTextFullSize();
void NdsStoreDraw(const Surface &out); /* NDS-TIENDA */
#ifdef __NDS__ /* NDS-PROF */
extern "C" unsigned nds_usec(void);
extern "C" void nds_prof_add(int which, unsigned us);
extern "C" const char *nds_prof_line(int n);
#endif
extern "C" void nds_ui_menu_keys(int on); /* NDS-BOTONES3 */
extern "C" void nds_ui_store(int on); /* NDS-TIENDA2 */
extern "C" void nds_ui_dialog(int on); /* NDS-DIALOGO */
extern "C" void nds_ui_spells(int on); /* NDS-HECHIZOS */
extern "C" void nds_ui_gmenu(int on); /* NDS-MENUTRANS */
extern "C" void nds_ui_wide(int w); /* NDS-PANELANCHO */
extern "C" void nds_ui_friendly(int f); /* NDS-AMISTAD */
void NdsDrawDurIcons(const Surface &out); /* NDS-DURABILIDAD */
void NdsPouchSync(Player &player); /* NDS-MONEDERO */
extern "C" void nds_levelup(int lvl); /* NDS-NIVEL: aviso de nivel */
extern "C" void nds_ui_statpts(int on);
extern "C" int nds_take_chrpanel(void);
extern "C" int nds_take_friendly(void);
extern "C" void nds_hud_frame(const unsigned char *panel, int pitch, int xpPermille);
SDL_Surface *NdsUiSurface();
namespace {
SDL_Surface *NdsUiSdl;
int NdsUiMode() /* NDS-ITEMTXT3: el panel de unico ya no ocupa la tactil (va arriba) */
{
	const bool left = IsLeftPanelOpen();
	const bool right = IsRightPanelOpen() || DropGoldFlag;
	const bool store = IsPlayerInStore() && !qtextflag;
	if (qtextflag || SpellSelectFlag || HelpFlag || ChatLogFlag || gmenu_is_active() || DoomFlag || (left && (right || store)) || (store && NdsStoreTextFullSize()))
		return 3;
	if (left)
		return 1;
	if (right || store)
		return 2;
	return 0;
}
#endif
#if defined(HELLSPAWN) && defined(__3DS__)
static void HsZoomWorld(const Surface &out)
{ /* HS3DS-ZOOM15: acercar el mundo: el recuadro central se estira a 640x384 en la propia imagen */
	const Rectangle r = HsCropRect();
	if (r.size.width >= 640 && r.size.height >= 384)
		return;
	static std::vector<uint8_t> tmp;
	static int sxTab[640];
	static int tabW = 0;
	tmp.resize(static_cast<size_t>(r.size.width) * r.size.height);
	for (int y = 0; y < r.size.height; y++)
		std::memcpy(&tmp[static_cast<size_t>(y) * r.size.width], out.at(r.position.x, r.position.y + y), r.size.width);
	if (tabW != r.size.width) {
		for (int x = 0; x < 640; x++)
			sxTab[x] = x * r.size.width / 640;
		tabW = r.size.width;
	}
	for (int y = 0; y < 384; y++) {
		const uint8_t *src = &tmp[static_cast<size_t>(y * r.size.height / 384) * r.size.width];
		uint8_t *dst = out.at(0, y);
		for (int x = 0; x < 640; x++)
			dst[x] = src[sxTab[x]];
	}
}
#endif
void DrawView(const Surface &out, Point startPosition)
{
#ifdef __NDS__ /* NDS-UI */
	if (NdsUiSdl == nullptr)
		NdsUiSdl = NdsUiSurface();
	const Surface ui = NdsUiSdl != nullptr ? Surface(NdsUiSdl) : out;
	const int ndsUiMode = NdsUiSdl != nullptr ? NdsUiMode() : 0;
	nds_ui_menu_keys((IsPlayerInStore() || gmenu_is_active() || qtextflag || QuestLogIsOpen || HelpFlag || ChatLogFlag || DoomFlag) ? 1 : 0); /* NDS-BOTONES3 */
	nds_ui_store((ndsUiMode == 2 && IsPlayerInStore() && !qtextflag && !IsRightPanelOpen() && !DropGoldFlag) ? 1 : 0); /* NDS-TIENDA2 */
	nds_ui_dialog(qtextflag ? 1 : 0); /* NDS-DIALOGO */
	nds_ui_spells(SpellSelectFlag ? 1 : 0); /* NDS-HECHIZOS */
	nds_ui_gmenu(gmenu_is_active() ? 1 : 0); /* NDS-MENUTRANS */
	nds_ui_wide(((ndsUiMode == 1 && CharFlag) ? 1 : 0) | ((ndsUiMode == 2 && SpellbookFlag) ? 2 : 0) | ((ndsUiMode == 1 && QuestLogIsOpen) ? 4 : 0)); /* NDS-PANELANCHO + NDS-MISIONES */
	nds_ui_friendly(gbIsMultiplayer ? (MyPlayer->friendlyMode ? 1 : 2) : 0); /* NDS-AMISTAD */
	NdsPouchSync(*MyPlayer); /* NDS-MONEDERO */
	if (gbIsMultiplayer && nds_take_friendly() != 0)
		NetSendCmd(true, CMD_FRIENDLYMODE);
	{ /* NDS-NIVEL: aviso al subir un nivel y boton "+" mientras haya puntos */
		static int ndsLastLvl = -1;
		const int ndsLvl = static_cast<int>(MyPlayer->getCharacterLevel());
		if (ndsLastLvl > 0 && ndsLvl == ndsLastLvl + 1)
			nds_levelup(ndsLvl);
		ndsLastLvl = ndsLvl;
		nds_ui_statpts(MyPlayer->_pStatPts > 0 ? 1 : 0);
		if (nds_take_chrpanel() != 0 && !CharFlag)
			OpenCharPanel();
	}
	if (ndsUiMode != 0) {
		for (int y = 0; y < 339; y++) /* NDS-HUD: no borrar el panel (filas 339-479) */
			std::memset(ui.at(448, y), 0, 640);
	}
#else
	const Surface &ui = out;
#endif
#ifdef _DEBUG
	DebugCoordsMap.clear();
#endif
	Displacement offset = {};
	{ CalcFirstTilePosition(startPosition, offset); nds_lua_check(100); } /* NDS-CHECK2 */
	{ const unsigned ndsPg = nds_usec(); DrawGame(out, startPosition, offset); nds_prof_add(1, nds_usec() - ndsPg); /* NDS-PROF */ nds_lua_check(101); } /* NDS-CHECK2 */
#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-PANT4: zona de la tactil (x 80-719, filas 480-831) */
	const uint64_t hsMt0 = svcGetSystemTick(); /* HS3DS-MEDIR */
	FillRect(out, 0, 384, 640, 96, 0); /* HS3DS-ZOOM: hueco entre el mundo y la zona tactil */
	{ /* HS3DS-MINIRAPIDO: con paneles abiertos se borra siempre; si no, minimapa 1 de cada 4 fotogramas */
		static int hsMiniCnt = 0;
		static bool hsPanelsWere = true;
		const bool hsPanels = IsLeftPanelOpen() || IsRightPanelOpen();
		if (hsPanels || hsPanels != hsPanelsWere || (++hsMiniCnt & 3) == 0) {
			FillRect(out, 0, 480, 640, 352, 0); /* HS3DS-ZOOMb */
			if (!hsPanels) {
				const AutomapType hsPrev = CurrentAutomapType;
				CurrentAutomapType = AutomapType::Minimap;
				DrawAutomap(out.subregion(0, 480, 640, 339)); /* HS3DS-ZOOMc */
				CurrentAutomapType = hsPrev;
			}
		}
		hsPanelsWere = hsPanels;
	}
	if (gbIsMultiplayer) { /* HS3DS-PAZPVP3: recuadro arriba a la derecha de la pantalla de abajo */
		if (HsFriendlyReq) {
			HsFriendlyReq = false;
			NetSendCmd(true, CMD_FRIENDLYMODE);
		}
		if (!IsLeftPanelOpen() && !IsRightPanelOpen()) {
			const bool hsPaz = MyPlayer->friendlyMode;
			const uint8_t hsCol = hsPaz ? PAL16_BLUE + 4 : PAL16_RED + 4;
			FillRect(out, 528, 486, 104, 46, hsCol);
			FillRect(out, 531, 489, 98, 40, 0);
			DrawString(out, hsPaz ? "PAZ" : "PVP", { { 528, 486 }, { 104, 46 } },
			    { .flags = UiFlags::FontSize30 | (hsPaz ? UiFlags::ColorBlue : UiFlags::ColorRed) | UiFlags::AlignCenter | UiFlags::VerticalCenter });
		}
	}
	HsPerfMiniSum += svcGetSystemTick() - hsMt0; /* HS3DS-MEDIR */
	if (AutomapActive && CurrentAutomapType != AutomapType::Minimap)
		{ /* mapa grande: arriba, sobre el mundo (HS3DS-ZOOM8: dentro del recuadro) */
			const Rectangle hsR = HsCropRect();
			DrawAutomap(out.subregion(hsR.position.x, hsR.position.y, hsR.size.width, hsR.size.height));
		}
#else
	if (AutomapActive) {
		{ DrawAutomap(out.subregionY(0, gnViewportHeight)); nds_lua_check(102); } /* NDS-CHECK2 */
	}
#endif
#ifdef _DEBUG
	bool debugGridTextNeeded = IsDebugGridTextNeeded();
	if (debugGridTextNeeded || DebugGrid) {
		// force redrawing or debug stuff stays on panel on 640x480 resolution
		{ RedrawEverything(); nds_lua_check(103); } /* NDS-CHECK2 */
		std::string debugGridText;
		bool megaTiles = IsDebugGridInMegatiles();

		for (auto [dunCoordVal, pixelCoords] : DebugCoordsMap) {
			Point dunCoords = { dunCoordVal % MAXDUNX, dunCoordVal / MAXDUNX };
			if (megaTiles && (dunCoords.x % 2 == 1 || dunCoords.y % 2 == 1))
				continue;
			if (megaTiles)
				pixelCoords += Displacement { 0, TILE_HEIGHT / 2 };
			if (*GetOptions().Graphics.zoom)
				pixelCoords *= 2;
			if (debugGridTextNeeded && GetDebugGridText(dunCoords, debugGridText)) {
				Size tileSize = { TILE_WIDTH, TILE_HEIGHT };
				if (*GetOptions().Graphics.zoom)
					tileSize *= 2;
				{ DrawString(out, debugGridText, { pixelCoords - Displacement { 0, tileSize.height }, tileSize },
				    { .flags = UiFlags::ColorRed | UiFlags::AlignCenter | UiFlags::VerticalCenter }); nds_lua_check(104); } /* NDS-CHECK2 */
			}
			if (DebugGrid) {
				int halfTileWidth = TILE_WIDTH / 2;
				int halfTileHeight = TILE_HEIGHT / 2;
				if (*GetOptions().Graphics.zoom) {
					halfTileWidth *= 2;
					halfTileHeight *= 2;
				}
				const Point center { pixelCoords.x + halfTileWidth, pixelCoords.y - halfTileHeight };

				if (megaTiles) {
					halfTileWidth *= 2;
					halfTileHeight *= 2;
				}

				const uint8_t col = PAL16_BEIGE;
				for (const auto &[originX, dx] : { std::pair(center.x - halfTileWidth, 1), std::pair(center.x + halfTileWidth, -1) }) {
					// We only need to draw half of the grid cell boundaries (one triangle).
					// The other triangle will be drawn when drawing the adjacent grid cells.
					const int dy = 1;
					Point from { originX, center.y };
					int height = halfTileHeight;
					if (out.InBounds(from) && out.InBounds(from + Displacement { 2 * dx * height, dy * height })) {
						uint8_t *dst = out.at(from.x, from.y);
						const int pitch = out.pitch();
						while (height-- > 0) {
							*dst = col;
							dst += dx;
							*dst = col;
							dst += dx;
							dst += static_cast<ptrdiff_t>(dy * pitch);
						}
					} else {
						while (height-- > 0) {
							out.SetPixel(from, col);
							from.x += dx;
							out.SetPixel(from, col);
							from.x += dx;
							from.y += dy;
						}
					}
				}
			}
		}
	}
#endif
	{ DrawItemNameLabels(out); nds_lua_check(105); } /* NDS-CHECK2 */
	{ DrawMonsterHealthBar(out); nds_lua_check(106); } /* NDS-CHECK2 */
	{ DrawFloatingNumbers(out, startPosition, offset); nds_lua_check(107); } /* NDS-CHECK2 */
#if defined(HELLSPAWN) && defined(__3DS__)
	if (HsCropActive())
		HsZoomWorld(out); /* HS3DS-ZOOM20: desde aqui, dialogos y menus a tamano normal sobre el mundo acercado */
#endif

	if (IsPlayerInStore() && !qtextflag)
		{ DrawSText(ui); nds_lua_check(108); } /* NDS-CHECK2 */
	if (invflag) {
		{ DrawInv(ui); nds_lua_check(109); } /* NDS-CHECK2 */
	} else if (SpellbookFlag) {
		{ DrawSpellBook(ui); nds_lua_check(110); } /* NDS-CHECK2 */
	}

#ifdef __NDS__ /* NDS-DURABILIDAD: arriba junto al minimapa, no en la tactil */
	if (NdsUiSdl != nullptr)
		NdsDrawDurIcons(ui);
	else
#endif
	{ DrawDurIcon(ui); nds_lua_check(111); } /* NDS-CHECK2 */

#ifdef __NDS__ /* NDS-NIVELBOTON: no tapar el menu, los dialogos ni la lista de hechizos */
	if (ndsUiMode != 3)
#endif
	{ DrawLevelButton(ui); nds_lua_check(112); } /* NDS-CHECK2 */

	if (CharFlag) {
		{ DrawChr(ui); nds_lua_check(113); } /* NDS-CHECK2 */
	} else if (QuestLogIsOpen) {
		{ DrawQuestLog(ui); nds_lua_check(114); } /* NDS-CHECK2 */
	} else if (IsStashOpen) {
		{ DrawStash(ui); nds_lua_check(115); } /* NDS-CHECK2 */
	} else if (IsVisualStoreOpen) {
		{ DrawVisualStore(ui); nds_lua_check(116); } /* NDS-CHECK2 */
	}

	if (ShowUniqueItemInfoBox) {
		{ DrawUniqueInfo(ui); nds_lua_check(117); } /* NDS-CHECK2 */
	}
	if (qtextflag) {
		{ DrawQText(ui); nds_lua_check(118); } /* NDS-CHECK2 */
	}
	if (SpellSelectFlag) {
		{ DrawSpellList(ui); nds_lua_check(119); } /* NDS-CHECK2 */
	}
	if (DropGoldFlag) {
		{ DrawGoldSplit(ui); nds_lua_check(120); } /* NDS-CHECK2 */
	}
	{ DrawGoldWithdraw(ui); nds_lua_check(121); } /* NDS-CHECK2 */
	if (HelpFlag) {
		{ DrawHelp(ui); nds_lua_check(122); } /* NDS-CHECK2 */
	}
	if (ChatLogFlag) {
		{ DrawChatLog(ui); nds_lua_check(123); } /* NDS-CHECK2 */
	}
	if (MyPlayerIsDead) {
		{ RedBack(out); nds_lua_check(124); } /* NDS-CHECK2 */
		{ DrawDeathText(out); nds_lua_check(125); } /* NDS-CHECK2 */
	} else if (PauseMode != 0) {
		{ gmenu_draw_pause(out); nds_lua_check(126); } /* NDS-CHECK2 */
	}
#ifdef __NDS__ /* NDS-MSGFIX: al terminar un aviso (Game saved...), redibujar todo para borrar su recuadro */
	{
		static bool ndsMsgWas = false;
		const bool ndsMsgNow = IsDiabloMsgAvailable();
		if (ndsMsgWas && !ndsMsgNow)
			RedrawEverything();
		ndsMsgWas = ndsMsgNow;
	}
#endif
	if (IsDiabloMsgAvailable()) {
#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-MENSAJES: en el centro del mundo de arriba */
		DrawDiabloMsg(out.subregionY(0, gnViewportHeight));
#else
		{ DrawDiabloMsg(out.subregionY(0, out.h() - GetMainPanel().size.height)); nds_lua_check(127); } /* NDS-CHECK2 */
#endif
	}

	{ DrawControllerModifierHints(ui); nds_lua_check(128); } /* NDS-CHECK2 */
	{ DrawPlrMsg(out); nds_lua_check(129); } /* NDS-CHECK2 */
	{ gmenu_draw(ui); nds_lua_check(130); } /* NDS-CHECK2 */
	{ doom_draw(ui); nds_lua_check(131); } /* NDS-CHECK2 */
	{ DrawInfoBox(ui); nds_lua_check(132); } /* NDS-CHECK2 */
#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-DESCRIPCION: con paneles abiertos, el texto del cuadro del panel sale arriba */
	if ((IsLeftPanelOpen() || IsRightPanelOpen()) && !InfoString.empty()) {
		std::string hsText(InfoString.str()); /* HS3DS-UNICO3 */
		if (ShowUniqueItemInfoBox)
			hsText += HsUniqueItemText();
		hsText = WordWrapString(hsText, 560 - 12, GameFont24, 1); /* HS3DS-ZOOM10 + ZOOM22 */
		const int hsLines = static_cast<int>(std::count(hsText.begin(), hsText.end(), '\n')) + 1;
		constexpr int hsLh = 26;
		const Rectangle hsR { { 0, 0 }, { 640, 384 } }; /* HS3DS-ZOOM9 + ZOOM21: despues del acercamiento */
		const int hsW = std::min(560, hsR.size.width - 16);
		const int hsH = hsLines * hsLh + 14;
		const int hsX = hsR.position.x + (hsR.size.width - hsW) / 2;
		const int hsY = hsR.position.y + 6;
		DrawHalfTransparentRectTo(out, hsX, hsY, hsW, hsH);
		DrawHalfTransparentRectTo(out, hsX, hsY, hsW, hsH); /* dos veces: mas oscuro, se lee mejor */
		DrawHorizontalLine(out, { hsX, hsY }, hsW, PAL16_YELLOW + 8);
		DrawHorizontalLine(out, { hsX, hsY + hsH - 1 }, hsW, PAL16_YELLOW + 8);
		DrawVerticalLine(out, { hsX, hsY }, hsH, PAL16_YELLOW + 8);
		DrawVerticalLine(out, { hsX + hsW - 1, hsY }, hsH, PAL16_YELLOW + 8);
		DrawString(out, hsText, Rectangle { { hsX + 6, hsY + 7 }, { hsW - 12, hsH - 14 } },
		    { .flags = InfoColor | UiFlags::AlignCenter | UiFlags::FontSize24, .spacing = 1, .lineHeight = hsLh });
	}
#endif
	UpdateLifeManaPercent(); // Update life/mana totals before rendering any portion of the flask.
#ifdef __NDS__ /* NDS-HUD3: limpiar lo que queda detras de la parte alta de los frascos */
	if (NdsUiSdl != nullptr) {
		for (int y = 339; y < 352; y++) {
			if (!IsLeftPanelOpen())
				std::memset(ui.at(448 + 107, y), 0, 62);
			if (!IsRightPanelOpen())
				std::memset(ui.at(448 + 475, y), 0, 62);
		}
	}
#endif
	{ DrawLifeFlaskUpper(ui); nds_lua_check(133); } /* NDS-CHECK2 */
	{ DrawManaFlaskUpper(ui); nds_lua_check(134); } /* NDS-CHECK2 */
#ifdef __NDS__ /* NDS-UI: cursor dentro del panel y aviso a la capa SDL */
	if (ndsUiMode != 0 && MousePosition.x >= 448 && pcurs > CURSOR_NONE) {
		const Size cs = GetInvItemSize(pcurs);
		if (cs.width > 0 && cs.height > 0) {
			const Displacement off = !MyPlayer->HoldItem.isEmpty() ? Displacement { cs / 2 } : Displacement { 0 };
			DrawSoftwareCursor(ui, MousePosition - off + Displacement { 0, cs.height - 1 }, pcurs);
		}
	}
	if (NdsUiSdl != nullptr)
		nds_ui_frame(ui.at(448, 0), ui.pitch(), ndsUiMode);
#endif
}

/**
 * @brief Display the current average FPS over 1 sec
 */
void DrawFPS(const Surface &out)
{
	static int framesSinceLastUpdate = 0;
	static std::string_view formatted {};

	if (!frameflag || !gbActive) {
		return;
	}

	framesSinceLastUpdate++;
	const uint32_t runtimeInMs = SDL_GetTicks();
	const uint32_t msSinceLastUpdate = runtimeInMs - lastFpsUpdateInMs;
	if (msSinceLastUpdate >= 1000) {
		lastFpsUpdateInMs = runtimeInMs;
		constexpr int FpsPow10 = 10;
		const uint32_t fps = 1000 * FpsPow10 * framesSinceLastUpdate / msSinceLastUpdate;
		framesSinceLastUpdate = 0;

		static char buf[15] {};
		const char *end = fps >= 100 * FpsPow10
		    ? BufCopy(buf, fps / FpsPow10, " FPS")
		    : BufCopy(buf, fps / FpsPow10, ".", fps % FpsPow10, " FPS");
		formatted = { buf, static_cast<std::string_view::size_type>(end - buf) };
	};
	DrawString(out, formatted, Point { 8, 8 }, { .flags = UiFlags::ColorRed });
}

/**
 * @brief Update part of the screen from the back buffer
 */
void DoBlitScreen(Rectangle area)
{
#ifdef DEBUG_DO_BLIT_SCREEN
	const Surface &out = GlobalBackBuffer();
	const uint8_t debugColor = PAL8_RED;
	DrawHorizontalLine(out, area.position, area.size.width, debugColor);
	DrawHorizontalLine(out, area.position + Displacement { 0, area.size.height - 1 }, area.size.width, debugColor);
	DrawVerticalLine(out, area.position, area.size.height, debugColor);
	DrawVerticalLine(out, area.position + Displacement { area.size.width - 1, 0 }, area.size.height, debugColor);
#endif
	SDL_Rect srcRect = MakeSdlRect(area);
	SDL_Rect dstRect = MakeSdlRect(area);
	BltFast(&srcRect, &dstRect);
}

/**
 * @brief Check render pipeline and update individual screen parts
 * @param out Output surface.
 * @param dwHgt Section of screen to update from top to bottom
 * @param drawDesc Render info box
 * @param drawHp Render health bar
 * @param drawMana Render mana bar
 * @param drawSbar Render belt
 * @param drawBtn Render panel buttons
 */
void DrawMain(int dwHgt, bool drawDesc, bool drawHp, bool drawMana, bool drawSbar, bool drawBtn)
{
	if (!gbActive) {
		return;
	}

	assert(dwHgt >= 0 && dwHgt <= gnScreenHeight);

	if (dwHgt > 0) {
		DoBlitScreen({ { 0, 0 }, { gnScreenWidth, dwHgt } });
	}
	if (dwHgt < gnScreenHeight) {
		const Point mainPanelPosition = GetMainPanel().position;
		if (drawSbar) {
			DoBlitScreen({ mainPanelPosition + Displacement { 204, 5 }, { 232, 28 } });
		}
		if (drawDesc) {
			if (ChatFlag) {
				// When chat input is displayed, the belt is hidden and the chat moves up.
				DoBlitScreen({ mainPanelPosition + Displacement { 171, 6 }, { 298, 116 } });
			} else {
				DoBlitScreen({ mainPanelPosition + Displacement { InfoBoxRect.position.x, InfoBoxRect.position.y }, { InfoBoxRect.size } });
			}
		}
		if (drawMana) {
			DoBlitScreen({ mainPanelPosition + Displacement { 460, 0 }, { 88, 72 } });
			DoBlitScreen({ mainPanelPosition + Displacement { 564, 64 }, { 56, 56 } });
		}
		if (drawHp) {
			DoBlitScreen({ mainPanelPosition + Displacement { 96, 0 }, { 88, 72 } });
		}
		if (drawBtn) {
			DoBlitScreen({ mainPanelPosition + Displacement { 8, 7 }, { 74, 114 } });
			DoBlitScreen({ mainPanelPosition + Displacement { 559, 7 }, { 74, 48 } });
			if (gbIsMultiplayer) {
				DoBlitScreen({ mainPanelPosition + Displacement { 86, 91 }, { 34, 32 } });
				DoBlitScreen({ mainPanelPosition + Displacement { 526, 91 }, { 34, 32 } });
			}
		}
		if (PrevCursorRect.size.width != 0 && PrevCursorRect.size.height != 0) {
			DoBlitScreen(PrevCursorRect);
		}
		const Rectangle &cursorRect = GetDrawnCursor().rect;
		if (cursorRect.size.width != 0 && cursorRect.size.height != 0) {
			DoBlitScreen(cursorRect);
		}
	}
}

void OptionShowFPSChanged()
{
	if (*GetOptions().Graphics.showFPS)
		EnableFrameCount();
	else
		frameflag = false;
}
const auto OptionChangeHandlerShowFPS = (GetOptions().Graphics.showFPS.SetValueChangedCallback(OptionShowFPSChanged), true);

} // namespace

Displacement GetOffsetForWalking(const AnimationInfo &animationInfo, const Direction dir, bool cameraMode /*= false*/)
{
	// clang-format off
	//                                           South,        SouthWest,    West,         NorthWest,    North,        NorthEast,     East,         SouthEast,
	constexpr Displacement MovingOffset[8]   = { {   0,  32 }, { -32,  16 }, { -64,   0 }, { -32, -16 }, {   0, -32 }, {  32, -16 },  {  64,   0 }, {  32,  16 } };
	// clang-format on

	const uint8_t animationProgress = animationInfo.getAnimationProgress();
	Displacement offset = MovingOffset[static_cast<size_t>(dir)];
	offset *= animationProgress;
	offset /= AnimationInfo::baseValueFraction;

	if (cameraMode) {
		offset = -offset;
	}

	return offset;
}

void ClearCursor() // CODE_FIX: this was supposed to be in cursor.cpp
{
	PrevCursorRect = {};
}

void ShiftGrid(Point *offset, int horizontal, int vertical)
{
	offset->x += vertical + horizontal;
	offset->y += vertical - horizontal;
}

int RowsCoveredByPanel()
{
	const auto &mainPanelSize = GetMainPanel().size;
	if (GetScreenWidth() <= mainPanelSize.width) {
		return 0;
	}

	int rows = mainPanelSize.height / TILE_HEIGHT;
	if (*GetOptions().Graphics.zoom) {
		rows /= 2;
	}

	return rows;
}

void CalcTileOffset(int *offsetX, int *offsetY)
{
	const uint16_t screenWidth = GetScreenWidth();
	const uint16_t viewportHeight = GetViewportHeight();

	int x;
	int y;

	if (!*GetOptions().Graphics.zoom) {
		x = screenWidth % TILE_WIDTH;
		y = viewportHeight % TILE_HEIGHT;
	} else {
		x = (screenWidth / 2) % TILE_WIDTH;
		y = (viewportHeight / 2) % TILE_HEIGHT;
	}

	if (x != 0)
		x = (TILE_WIDTH - x) / 2;
	if (y != 0)
		y = (TILE_HEIGHT - y) / 2;

	*offsetX = x;
	*offsetY = y;
}

void TilesInView(int *rcolumns, int *rrows)
{
	const uint16_t screenWidth = GetScreenWidth();
	const uint16_t viewportHeight = GetViewportHeight();

	int columns = screenWidth / TILE_WIDTH;
	if ((screenWidth % TILE_WIDTH) != 0) {
		columns++;
	}
	int rows = viewportHeight / TILE_HEIGHT;
	if ((viewportHeight % TILE_HEIGHT) != 0) {
		rows++;
	}

	if (*GetOptions().Graphics.zoom) {
		// Half the number of tiles, rounded up
		if ((columns & 1) != 0) {
			columns++;
		}
		columns /= 2;
		if ((rows & 1) != 0) {
			rows++;
		}
		rows /= 2;
	}

	*rcolumns = columns;
	*rrows = rows;
}

void CalcViewportGeometry()
{
	const int zoomFactor = *GetOptions().Graphics.zoom ? 2 : 1;
	const int screenWidth = GetScreenWidth() / zoomFactor;
	const int screenHeight = GetScreenHeight() / zoomFactor;
	const int panelHeight = GetMainPanel().size.height / zoomFactor;
	const int pixelsToPanel = screenHeight - panelHeight;
	Point playerPosition { screenWidth / 2, pixelsToPanel / 2 };
#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-CENTRO: centro del mundo (480 filas), no de la imagen entera */
	playerPosition.y = (GetViewportHeight() / zoomFactor) / 2;
#endif

	if (*GetOptions().Graphics.zoom)
		playerPosition.y += TILE_HEIGHT / 4;

	const int tilesToTop = (playerPosition.y + TILE_HEIGHT - 1) / TILE_HEIGHT;
	const int tilesToLeft = (playerPosition.x + TILE_WIDTH - 1) / TILE_WIDTH;

	// Location of the center of the tile from which to start rendering, relative to the viewport origin
	Point startPosition = playerPosition - Displacement { tilesToLeft * TILE_WIDTH, tilesToTop * TILE_HEIGHT };

	// Position of the tile from which to start rendering in tile space,
	// relative to the tile the player character occupies
	tileShift = { 0, 0 };
	tileShift += Displacement(Direction::North) * tilesToTop;
	tileShift += Displacement(Direction::West) * tilesToLeft;

	// The rendering loop expects to start on a row with fewer columns
	if (tilesToLeft * TILE_WIDTH >= playerPosition.x) {
		startPosition += Displacement { TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
		tileShift += Displacement(Direction::NorthEast);
	} else if (tilesToTop * TILE_HEIGHT < playerPosition.y) {
		// There is one row above the current row that needs to be rendered,
		// but we skip to the row above it because it has too many columns
		startPosition += Displacement { 0, -TILE_HEIGHT };
		tileShift += Displacement(Direction::North);
	}

	// Location of the bottom-left corner of the bounding box around the
	// tile from which to start rendering, relative to the viewport origin
	tileOffset = { startPosition.x - (TILE_WIDTH / 2), startPosition.y + (TILE_HEIGHT / 2) - 1 };

	// Compute the number of rows to be rendered as well as
	// the number of columns to be rendered in the first row
	const int viewportHeight = GetViewportHeight() / zoomFactor;
	const Point renderStart = startPosition - Displacement { TILE_WIDTH / 2, TILE_HEIGHT / 2 };
	tileRows = (viewportHeight - renderStart.y + TILE_HEIGHT / 2 - 1) / (TILE_HEIGHT / 2);
	tileColumns = (screenWidth - renderStart.x + TILE_WIDTH - 1) / TILE_WIDTH;
}

Point GetScreenPosition(Point tile)
{
	Point firstTile = ViewPosition;
	Displacement offset = {};
	CalcFirstTilePosition(firstTile, offset);

	const Displacement delta = firstTile - tile;

	Point position {};
	position += delta.worldToScreen();
	position += offset;
	return position;
}

extern SDL_Surface *PalSurface;

void ClearScreenBuffer()
{
	if (HeadlessMode)
		return;

	assert(PalSurface != nullptr);
	SDL_FillSurfaceRect(PalSurface, nullptr, 0);
}

#ifdef _DEBUG
void ScrollView()
{
	if (!MyPlayer->HoldItem.isEmpty())
		return;

	if (MousePosition.x < 20) {
		if (dmaxPosition.y - 1 <= ViewPosition.y || dminPosition.x >= ViewPosition.x) {
			if (dmaxPosition.y - 1 > ViewPosition.y) {
				ViewPosition.y++;
			}
			if (dminPosition.x < ViewPosition.x) {
				ViewPosition.x--;
			}
		} else {
			ViewPosition.y++;
			ViewPosition.x--;
		}
	}
	if (MousePosition.x > gnScreenWidth - 20) {
		if (dmaxPosition.x - 1 <= ViewPosition.x || dminPosition.y >= ViewPosition.y) {
			if (dmaxPosition.x - 1 > ViewPosition.x) {
				ViewPosition.x++;
			}
			if (dminPosition.y < ViewPosition.y) {
				ViewPosition.y--;
			}
		} else {
			ViewPosition.y--;
			ViewPosition.x++;
		}
	}
	if (MousePosition.y < 20) {
		if (dminPosition.y >= ViewPosition.y || dminPosition.x >= ViewPosition.x) {
			if (dminPosition.y < ViewPosition.y) {
				ViewPosition.y--;
			}
			if (dminPosition.x < ViewPosition.x) {
				ViewPosition.x--;
			}
		} else {
			ViewPosition.x--;
			ViewPosition.y--;
		}
	}
	if (MousePosition.y > gnScreenHeight - 20) {
		if (dmaxPosition.y - 1 <= ViewPosition.y || dmaxPosition.x - 1 <= ViewPosition.x) {
			if (dmaxPosition.y - 1 > ViewPosition.y) {
				ViewPosition.y++;
			}
			if (dmaxPosition.x - 1 > ViewPosition.x) {
				ViewPosition.x++;
			}
		} else {
			ViewPosition.x++;
			ViewPosition.y++;
		}
	}
}
#endif

void EnableFrameCount()
{
	frameflag = true;
	lastFpsUpdateInMs = SDL_GetTicks();
}

void scrollrt_draw_game_screen()
{
	if (HeadlessMode)
		return;

	int hgt = 0;

	if (IsRedrawEverything()) {
		RedrawComplete();
		hgt = gnScreenHeight;
	}

	const Surface &out = GlobalBackBuffer();
	UndrawCursor(out);
	DrawCursor(out);
	DrawMain(hgt, false, false, false, false, false);

	RenderPresent();
}

#ifdef __NDS__ /* NDS-CHECK */
extern "C" void nds_lua_check(unsigned code);
#else /* NDS-CHECK */
#define nds_lua_check(c) ((void)0)
#endif /* NDS-CHECK */
void DrawAndBlit()
{
	if (!gbRunGame || HeadlessMode) {
		return;
	}

	int hgt = 0;
	bool drawHealth = IsRedrawComponent(PanelDrawComponent::Health);
	bool drawMana = IsRedrawComponent(PanelDrawComponent::Mana);
	bool drawControlButtons = IsRedrawComponent(PanelDrawComponent::ControlButtons);
	bool drawBelt = IsRedrawComponent(PanelDrawComponent::Belt);
	const bool drawChatInput = ChatFlag;
	bool drawInfoBox = false;
	bool drawCtrlPan = false;

	const Rectangle &mainPanel = GetMainPanel();

	if (gnScreenWidth > mainPanel.size.width || IsRedrawEverything()) {
		drawHealth = true;
		drawMana = true;
		drawControlButtons = true;
		drawBelt = true;
		drawInfoBox = false;
		drawCtrlPan = true;
		hgt = gnScreenHeight;
	} else if (IsRedrawViewport()) {
		drawInfoBox = true;
		drawCtrlPan = false;
		hgt = gnViewportHeight;
	}

	const Surface &out = GlobalBackBuffer();
#ifdef __NDS__ /* NDS-PROF */
	const unsigned ndsPf = nds_usec();
#endif
	UndrawCursor(out);
#ifdef __NDS__ /* NDS-HUD */
	const Surface pan = Surface(NdsUiSurface());
#else
	const Surface &pan = out;
#endif
	nds_lua_check(20); /* NDS-CHECK */

	nthread_UpdateProgressToNextGameTick();
	nds_lua_check(21); /* NDS-CHECK */

	this_sdl_thread::yield();
	nds_lua_check(22); /* NDS-CHECK */
#ifdef __NDS__
	const unsigned ndsPv = nds_usec();
#endif
	DrawView(out, ViewPosition);
#ifdef __NDS__
	nds_prof_add(2, nds_usec() - ndsPv); /* NDS-PROF */
#endif
	nds_lua_check(23); /* NDS-CHECK */
	if (drawCtrlPan) {
		DrawMainPanel(pan);
		nds_lua_check(24); /* NDS-CHECK */
	}
	if (drawHealth) {
		DrawLifeFlaskLower(pan, !drawCtrlPan);
		nds_lua_check(25); /* NDS-CHECK */
	}
	if (drawMana) {
		DrawManaFlaskLower(pan, !drawCtrlPan);
		nds_lua_check(26); /* NDS-CHECK */

		DrawSpell(pan);
		nds_lua_check(27); /* NDS-CHECK */
	}
	if (drawControlButtons) {
		DrawMainPanelButtons(pan);
		nds_lua_check(28); /* NDS-CHECK */
	}
	if (drawBelt) {
		DrawInvBelt(pan);
		nds_lua_check(29); /* NDS-CHECK */
	}
	if (drawChatInput) {
		DrawChatBox(pan);
		nds_lua_check(30); /* NDS-CHECK */
	}
	DrawXPBar(pan);
	nds_lua_check(31); /* NDS-CHECK */
	if (*GetOptions().Gameplay.showHealthValues)
		DrawFlaskValues(pan, { mainPanel.position.x + 134, mainPanel.position.y + 28 }, MyPlayer->_pHitPoints.whole(), MyPlayer->_pMaxHP.whole());
		nds_lua_check(32); /* NDS-CHECK */
	if (*GetOptions().Gameplay.showManaValues)
		DrawFlaskValues(pan, { mainPanel.position.x + mainPanel.size.width - 138, mainPanel.position.y + 28 },
		    (HasAnyOf(InspectPlayer->_pIFlags, ItemSpecialEffect::NoMana) || MyPlayer->hasNoMana()) ? 0 : MyPlayer->_pMana.whole(),
		    HasAnyOf(InspectPlayer->_pIFlags, ItemSpecialEffect::NoMana) ? 0 : MyPlayer->_pMaxMana.whole());
		nds_lua_check(33); /* NDS-CHECK */
	if (*GetOptions().Gameplay.floatingInfoBox)
		DrawFloatingInfoBox(out);
		nds_lua_check(34); /* NDS-CHECK */

	if ((*GetOptions().Gameplay.showMultiplayerPartyInfo != PartyPortraits::Disabled) && PartySidePanelOpen)
		DrawPartyMemberInfoPanel(out);
		nds_lua_check(35); /* NDS-CHECK */

#ifdef __NDS__ /* NDS-PROF */
	nds_prof_add(4, nds_usec() - ndsPf);
#endif
#ifdef __NDS__ /* NDS-HUD: avisar a la capa SDL (panel y experiencia) */
	{
		const Player &hudPlayer = *MyPlayer;
		int xp = 1000;
		if (!hudPlayer.isMaxCharacterLevel()) {
			const unsigned lvl = hudPlayer.getCharacterLevel();
			const uint64_t prev = GetNextExperienceThresholdForLevel(lvl - 1);
			const uint64_t next = GetNextExperienceThresholdForLevel(lvl);
			xp = (hudPlayer._pExperience <= prev || next <= prev) ? 0 : static_cast<int>((hudPlayer._pExperience - prev) * 1000 / (next - prev));
		}
		static unsigned ndsMapN; /* NDS-RAPIDO7: minimapa al cambiar de casilla, al entrar/salir de tienda o cada 15 fotogramas */
		static Point ndsMapTile;
		static bool ndsMapStore;
		bool ndsMapDue = false;
		if (MyPlayer->position.tile != ndsMapTile || IsPlayerInStore() != ndsMapStore || ++ndsMapN >= 15) {
			ndsMapTile = MyPlayer->position.tile;
			ndsMapStore = IsPlayerInStore();
			ndsMapN = 0;
			ndsMapDue = true;
		}
		const bool ndsStore = false; /* NDS-TIENDATXT: ya no se muestra el detalle con letra grande arriba (queda el minimapa) */
		if (ndsStore || ndsMapDue) { /* NDS-HUD3: minimapa en la zona libre de la superficie de interfaz (0,0)-(255,95) */
			const Surface mapOut = pan.subregion(0, 0, 256, 111); /* NDS-HUD6d: minimapa 256x111 */
			for (int y = 0; y < 111; y++)
				std::memset(mapOut.at(0, y), 0, 256);
			if (ndsStore) /* NDS-TIENDA: arriba el detalle de la tienda en vez del minimapa */
				NdsStoreDraw(mapOut);
			else {
			const AutomapType prevType = GetAutomapType();
			const Rectangle prevRect = MinimapRect;
			const int prevScale = MinimapScale;
			SetAutomapType(AutomapType::Minimap);
			MinimapRect = { { 2, 2 }, { 252, 107 } };
			MinimapScale = 25;
			const unsigned ndsPm = nds_usec();
			DrawAutomap(mapOut);
			nds_prof_add(3, nds_usec() - ndsPm); /* NDS-PROF */
#define NDS_MEDIDOR 0 /* NDS-SINMEDIDOR: 1 = mostrar el medidor en el minimapa */
			for (int ln = 0; ln < (NDS_MEDIDOR ? 4 : 0); ln++) /* NDS-PROF: medidas en el minimapa (NDS-RAPIDO5: 4 lineas) */
				DrawString(mapOut, nds_prof_line(ln), Point { 6, 38 + ln * 14 }, { .flags = UiFlags::ColorWhite });
			SetAutomapType(prevType);
			MinimapRect = prevRect;
			MinimapScale = prevScale;
			} /* NDS-TIENDA */
		}
		nds_hud_frame(pan.at(448, 352), pan.pitch(), xp);
	}
#endif
	DrawCursor(out);
	nds_lua_check(36); /* NDS-CHECK */

#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-ZOOM11: fps dentro del recuadro */
	{
		DrawFPS(out); /* HS3DS-ZOOM23: despues del acercamiento, esquina normal */
	}
#else
	DrawFPS(out);
#endif
	nds_lua_check(37); /* NDS-CHECK */

	lua::GameDrawComplete();
	nds_lua_check(38); /* NDS-CHECK */

	this_sdl_thread::yield();
	nds_lua_check(39); /* NDS-CHECK */
	DrawMain(hgt, drawInfoBox, drawHealth, drawMana, drawBelt, drawControlButtons);
	nds_lua_check(40); /* NDS-CHECK */

#ifdef _DEBUG
	DrawConsole(out);
	nds_lua_check(41); /* NDS-CHECK */
#endif

	RedrawComplete();
	nds_lua_check(42); /* NDS-CHECK */
	for (const PanelDrawComponent component : enum_values<PanelDrawComponent>()) {
		if (IsRedrawComponent(component)) {
			RedrawComponentComplete(component);
			nds_lua_check(43); /* NDS-CHECK */
		}
	}

	RenderPresent();
	nds_lua_check(44); /* NDS-CHECK */
}

} // namespace devilution
