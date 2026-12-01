#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#ifdef USE_SDL3
#include <SDL3/SDL_rect.h>
#else
#include <SDL.h>
#endif

#include "DiabloUI/diabloui.h"
#include "DiabloUI/ui_flags.hpp"
#include "DiabloUI/ui_item.h"
#include "engine/point.hpp"
#include "engine/render/text_render.hpp"
#include "multi.h"
#include "storm/storm_net.hpp"
#include "utils/format.hpp"
#include "utils/language.h"
#include "utils/ui_fwd.h"
#include "utils/utf8.hpp"

namespace devilution {

int provider;
const char *ConnectionNames[] {
#ifdef __NDS__ /* NDS-MP2 */
	"DSi local",
#elif defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-UDS3 */
	"3DS local",
#else
	"ZeroTier",
#endif
	N_("Client-Server (TCP)"),
	N_("Offline"),
};

namespace {

char selconn_MaxPlayers[64];
char selconn_Description[256];
char selconn_Gateway[129];
bool selconn_ReturnValue = false;
bool selconn_EndMenu = false;
GameData *selconn_GameData;

std::vector<std::unique_ptr<UiListItem>> vecConnItems;
std::vector<std::unique_ptr<UiItemBase>> vecSelConnDlg;

#define DESCRIPTION_WIDTH 205
#if defined(__NDS__) || (defined(HELLSPAWN) && defined(__3DS__)) /* HS3DS-MENUS2 NDS-SELMULTI: letra grande en los menus de multijugador */
#define NDS_DESC_FLAGS (UiFlags::FontSize24 | UiFlags::ColorUiSilver)
#define NDS_DESC_LH 24
#define NDS_WRAP_FONT GameFont24
#define NDS_LIST_FONT UiFlags::FontSize30
#define NDS_LIST_H 33
#define NDS_TXT(largo, corto) std::string_view(corto)
#else
#define NDS_DESC_FLAGS (UiFlags::FontSize12 | UiFlags::ColorUiSilverDark)
#define NDS_DESC_LH 16
#define NDS_WRAP_FONT GameFont12
#define NDS_LIST_FONT UiFlags::FontSize24
#define NDS_LIST_H 26
#define NDS_TXT(largo, corto) _(largo)
#endif

void SelconnEsc();
void SelconnFocus(size_t value);
void SelconnSelect(size_t value);

void SelconnLoad()
{
	LoadBackgroundArt("ui_art\\selconn");

#ifndef NONET
#if defined(__NDS__) || (defined(HELLSPAWN) && defined(__3DS__)) /* NDS-MP2 + HS3DS-UDS4 */
	vecConnItems.push_back(std::make_unique<UiListItem>(std::string_view(ConnectionNames[SELCONN_ZT]), SELCONN_ZT));
#endif
#ifndef DISABLE_ZERO_TIER
	vecConnItems.push_back(std::make_unique<UiListItem>(std::string_view(ConnectionNames[SELCONN_ZT]), SELCONN_ZT));
#endif
#ifndef DISABLE_TCP
	vecConnItems.push_back(std::make_unique<UiListItem>(_(ConnectionNames[SELCONN_TCP]), SELCONN_TCP));
#endif
#endif
	vecConnItems.push_back(std::make_unique<UiListItem>(std::string_view(ConnectionNames[SELCONN_LOOPBACK]), SELCONN_LOOPBACK)); /* NDS-OFFLINE */

	UiAddBackground(&vecSelConnDlg);
	UiAddLogo(&vecSelConnDlg);

	const Point uiPosition = GetUIRectangle().position;

	const SDL_Rect rect1 = { (Sint16)(uiPosition.x + 24), ((Sint16)(uiPosition.y + 161)), 590, 35 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(_("Multi Player Game").data(), rect1, UiFlags::AlignCenter | UiFlags::FontSize30 | UiFlags::ColorUiSilver, 3));

#if defined(__NDS__) || (defined(HELLSPAWN) && defined(__3DS__)) /* HS3DS-MENUS2 NDS-SELMULTI: textos de la izquierda a tamano 24; sin "no gateway needed" */
	const SDL_Rect rect2 = { (Sint16)(uiPosition.x + 35), (Sint16)(uiPosition.y + 214), DESCRIPTION_WIDTH, 26 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(selconn_MaxPlayers, rect2, NDS_DESC_FLAGS));

	const SDL_Rect rect3 = { (Sint16)(uiPosition.x + 35), (Sint16)(uiPosition.y + 250), DESCRIPTION_WIDTH, 26 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(_("Requirements:").data(), rect3, NDS_DESC_FLAGS));

	const SDL_Rect rect4 = { (Sint16)(uiPosition.x + 35), (Sint16)(uiPosition.y + 280), DESCRIPTION_WIDTH, 140 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(selconn_Description, rect4, NDS_DESC_FLAGS, 1, NDS_DESC_LH));
#else
	const SDL_Rect rect2 = { (Sint16)(uiPosition.x + 35), (Sint16)(uiPosition.y + 218), DESCRIPTION_WIDTH, 21 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(selconn_MaxPlayers, rect2, UiFlags::FontSize12 | UiFlags::ColorUiSilverDark));

	const SDL_Rect rect3 = { (Sint16)(uiPosition.x + 35), (Sint16)(uiPosition.y + 256), DESCRIPTION_WIDTH, 21 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(_("Requirements:").data(), rect3, UiFlags::FontSize12 | UiFlags::ColorUiSilverDark));

	const SDL_Rect rect4 = { (Sint16)(uiPosition.x + 35), (Sint16)(uiPosition.y + 275), DESCRIPTION_WIDTH, 66 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(selconn_Description, rect4, UiFlags::FontSize12 | UiFlags::ColorUiSilverDark, 1, 16));

	const SDL_Rect rect5 = { (Sint16)(uiPosition.x + 30), (Sint16)(uiPosition.y + 356), 220, 31 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(_("no gateway needed").data(), rect5, UiFlags::AlignCenter | UiFlags::FontSize24 | UiFlags::ColorUiSilver, 0));

	const SDL_Rect rect6 = { (Sint16)(uiPosition.x + 35), (Sint16)(uiPosition.y + 393), DESCRIPTION_WIDTH, 21 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(selconn_Gateway, rect6, UiFlags::AlignCenter | UiFlags::FontSize12 | UiFlags::ColorUiSilverDark));
#endif

	const SDL_Rect rect7 = { (Sint16)(uiPosition.x + 300), (Sint16)(uiPosition.y + 211), 295, 33 };
	vecSelConnDlg.push_back(std::make_unique<UiArtText>(_("Select Connection").data(), rect7, UiFlags::AlignCenter | UiFlags::FontSize30 | UiFlags::ColorUiSilver, 3));

	const SDL_Rect rect8 = { (Sint16)(uiPosition.x + 16), (Sint16)(uiPosition.y + 427), 250, 35 };
	vecSelConnDlg.push_back(std::make_unique<UiArtTextButton>(_("Change Gateway"), nullptr, rect8, UiFlags::AlignCenter | UiFlags::VerticalCenter | UiFlags::FontSize30 | UiFlags::ColorUiGold | UiFlags::ElementHidden));

#if defined(__NDS__) || (defined(HELLSPAWN) && defined(__3DS__)) /* HS3DS-MENUS2 NDS-SELMULTI2: letra 42 (la del menu principal) */
	vecSelConnDlg.push_back(std::make_unique<UiList>(vecConnItems, vecConnItems.size(), uiPosition.x + 305, (uiPosition.y + 256), 285, 43, UiFlags::AlignCenter | UiFlags::FontSize42 | UiFlags::VerticalCenter | UiFlags::ColorUiGold));
#else
	vecSelConnDlg.push_back(std::make_unique<UiList>(vecConnItems, vecConnItems.size(), uiPosition.x + 305, (uiPosition.y + 256), 285, NDS_LIST_H, UiFlags::AlignCenter | NDS_LIST_FONT | UiFlags::VerticalCenter | UiFlags::ColorUiGoldDark)); /* NDS-SELMULTI */
#endif

	const SDL_Rect rect9 = { (Sint16)(uiPosition.x + 299), (Sint16)(uiPosition.y + 427), 140, 35 };
	vecSelConnDlg.push_back(std::make_unique<UiArtTextButton>(_("OK"), &UiFocusNavigationSelect, rect9, UiFlags::AlignCenter | UiFlags::VerticalCenter | UiFlags::FontSize30 | UiFlags::ColorUiGold));

	const SDL_Rect rect10 = { (Sint16)(uiPosition.x + 454), (Sint16)(uiPosition.y + 427), 144, 35 };
	vecSelConnDlg.push_back(std::make_unique<UiArtTextButton>(_("Cancel"), &UiFocusNavigationEsc, rect10, UiFlags::AlignCenter | UiFlags::VerticalCenter | UiFlags::FontSize30 | UiFlags::ColorUiGold));

	UiInitList(SelconnFocus, SelconnSelect, SelconnEsc, vecSelConnDlg, true);
}

void SelconnFree()
{
	ArtBackground = std::nullopt;

	vecConnItems.clear();

	vecSelConnDlg.clear();
}

void SelconnEsc()
{
	selconn_ReturnValue = false;
	selconn_EndMenu = true;
}

void SelconnFocus(size_t value)
{
	int players = MAX_PLRS;
	switch (vecConnItems[value]->m_value) {
	case SELCONN_TCP:
		CopyUtf8(selconn_Description, _("All computers must be connected to a TCP-compatible network."), sizeof(selconn_Description));
		players = MAX_PLRS;
		break;
	case SELCONN_ZT:
#ifdef __NDS__ /* NDS-MP2 */
		CopyUtf8(selconn_Description, GetLanguageCode() == "es" ? "DSi/3DS cercanas, sin router. Una crea la partida y las otras se unen." /* NDS-IDIOMA */
		    : "Nearby DSi/3DS, no router. One console creates the game and the others join.", sizeof(selconn_Description));
		players = 3; /* NDS-SELMULTI: anfitrion + 2 (NDS-3J) */
		break;
#elif defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-UDS5 */
		CopyUtf8(selconn_Description, GetLanguageCode() == "es" ? "3DS cercanas con Hellspawn, sin router. Una crea la partida y las otras se unen."
		    : "Nearby 3DS running Hellspawn, no router. One console creates the game and the others join.", sizeof(selconn_Description));
		players = 4;
		break;
#else
		CopyUtf8(selconn_Description, _("All computers must be connected to the internet."), sizeof(selconn_Description));
#endif
		players = MAX_PLRS;
		break;
	case SELCONN_LOOPBACK:
		CopyUtf8(selconn_Description, _("Play by yourself with no network exposure."), sizeof(selconn_Description));
		players = 1;
		break;
	}

#if defined(__NDS__) || (defined(HELLSPAWN) && defined(__3DS__)) /* HS3DS-MENUS2 NDS-SELMULTI: texto corto, cabe a tamano 24 */
	CopyUtf8(selconn_MaxPlayers, FormatRuntime(GetLanguageCode() == "es" ? "Jugadores: {:d}" : "Players: {:d}", players), sizeof(selconn_MaxPlayers)); /* NDS-OFFLINE */
#else
	CopyUtf8(selconn_MaxPlayers, FormatRuntime(_("Players Supported: {:d}"), players), sizeof(selconn_MaxPlayers));
#endif
	CopyUtf8(selconn_Description, WordWrapString(selconn_Description, DESCRIPTION_WIDTH, NDS_WRAP_FONT), sizeof(selconn_Description));
}

void SelconnSelect(size_t value)
{
	provider = vecConnItems[value]->m_value;

	SelconnFree();
	selconn_EndMenu = SNetInitializeProvider(provider, selconn_GameData);
	SelconnLoad();
}

} // namespace

bool UiSelectProvider(GameData *gameData)
{
	selconn_GameData = gameData;
	SelconnLoad();

	selconn_ReturnValue = true;
	selconn_EndMenu = false;
	while (!selconn_EndMenu) {
		UiClearScreen();
		UiPollAndRender();
	}
	SelconnFree();

	return selconn_ReturnValue;
}

} // namespace devilution
