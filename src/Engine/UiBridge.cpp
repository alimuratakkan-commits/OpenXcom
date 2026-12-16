/*
 * Agent UI bridge implementation. See UiBridge.h for the protocol.
 */
#include "UiBridge.h"
#include "Game.h"
#include "../Mod/ArticleDefinition.h"
#include "State.h"
#include "Options.h"
#include "Surface.h"
#include "InteractiveSurface.h"
#include "Action.h"
#include "../Interface/Window.h"
#include "../Interface/TextButton.h"
#include "../Interface/TextList.h"
#include "../Interface/Text.h"
#include "../Savegame/SavedGame.h"
#include "../Savegame/Ufo.h"
#include "../Savegame/Craft.h"
#include "../Savegame/AlienMission.h"
#include "../Savegame/MissionSite.h"
#include "../Savegame/AlienBase.h"
#include "../Mod/AlienDeployment.h"
#include "../Savegame/Base.h"
#include "../Savegame/BaseFacility.h"
#include "../Savegame/ItemContainer.h"
#include "../Savegame/SavedBattleGame.h"
#include "../Savegame/Node.h"
#include "../Savegame/BattleUnit.h"
#include "../Battlescape/BattlescapeState.h"
#include "../Battlescape/AbortMissionState.h"
#include "../Battlescape/InventoryState.h"
#include "../Battlescape/BattlescapeGame.h"
#include "../Battlescape/InfoboxOKState.h"
#include "../Menu/NewBattleState.h"
#include "../Battlescape/Map.h"
#include "../Battlescape/Camera.h"
#include "../Savegame/Tile.h"
#include "../Mod/MapData.h"
#include "../Menu/LoadGameState.h"
#include "../Menu/SaveGameState.h"
#include "../Geoscape/GeoscapeState.h"
#include "../Battlescape/Pathfinding.h"
#include "../Battlescape/TileEngine.h"
#include "../Battlescape/ProjectileFlyBState.h"
#include "../Battlescape/Projectile.h"
#include "../Battlescape/ExplosionBState.h"
#include "../Savegame/BattleItem.h"
#include "../Mod/RuleItem.h"
#include "../Mod/RuleInventory.h"
#include "../Mod/Mod.h"
#include "../Mod/RuleResearch.h"
#include "../Mod/RuleGlobe.h"
#include "../Mod/Texture.h"
#include "../Mod/Armor.h"
#include "../Savegame/Soldier.h"

#include <SDL.h>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <cxxabi.h>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <cctype>

namespace OpenXcom
{

UiBridge& UiBridge::instance()
{
	static UiBridge bridge;
	return bridge;
}

UiBridge::~UiBridge()
{
	if (_client != -1) ::close(_client);
	if (_listen != -1) ::close(_listen);
}

void UiBridge::open()
{
	_listen = ::socket(AF_INET, SOCK_STREAM, 0);
	if (_listen == -1)
		return;
	int one = 1;
	::setsockopt(_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in addr;
	std::memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons(static_cast<uint16_t>(Options::agentBridgePort));
	if (::bind(_listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == -1 ||
		::listen(_listen, 1) == -1)
	{
		::close(_listen);
		_listen = -1;
		return;
	}
	int flags = ::fcntl(_listen, F_GETFL, 0);
	::fcntl(_listen, F_SETFL, flags | O_NONBLOCK);
}

void UiBridge::closeClient()
{
	if (_client != -1)
	{
		::close(_client);
		_client = -1;
	}
	_in.clear();
	_out.clear();
}

void UiBridge::update(Game* game)
{
	if (_listen == -1)
	{
		open();
		if (_listen == -1)
			return;
	}
	if (_client == -1)
	{
		int c = ::accept(_listen, nullptr, nullptr);
		if (c == -1)
			return;
		int flags = ::fcntl(c, F_GETFL, 0);
		::fcntl(c, F_SETFL, flags | O_NONBLOCK);
		_client = c;
	}

	// Read (max ~4KB per frame), buffer partial lines across frames.
	char buf[4096];
	ssize_t n = ::recv(_client, buf, sizeof(buf), 0);
	if (n == 0)
	{
		closeClient();
		return;
	}
	if (n > 0)
		_in.append(buf, static_cast<size_t>(n));
	else if (errno != EAGAIN && errno != EWOULDBLOCK)
	{
		closeClient();
		return;
	}

	size_t nl;
	while ((_in.size() > 16384 && (nl = _in.find('\n')) == std::string::npos) || _in.size() > 65536)
		_in.clear(); // runaway input without newlines: drop buffer
	while ((nl = _in.find('\n')) != std::string::npos)
	{
		std::string line = _in.substr(0, nl);
		_in.erase(0, nl + 1);
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (!line.empty())
			handle(game, line);
	}

	checkPendingMove(game);

	// Flush pending output.
	while (!_out.empty())
	{
		ssize_t sent = ::send(_client, _out.data(), _out.size(), 0);
		if (sent > 0)
			_out.erase(0, static_cast<size_t>(sent));
		else if (errno != EAGAIN && errno != EWOULDBLOCK)
		{
			closeClient();
			return;
		}
		else
			break; // partial send; retry next frame
	}
}

static void jsonEscape(const std::string& s, std::string& out)
{
	for (char c : s)
	{
		switch (c)
		{
		case '"':  out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n";  break;
		case '\t': out += "\\t";  break;
		case '\r': out += "\\r";  break;
		default:
			if (static_cast<unsigned char>(c) < 0x20)
				out += ' ';
			else
				out += c;
		}
	}
}

static std::string stateName(const State* state)
{
	const std::type_info& ti = typeid(*state);
	int status = 0;
	char* demangled = abi::__cxa_demangle(ti.name(), nullptr, nullptr, &status);
	std::string name;
	if (demangled && status == 0)
	{
		name = demangled;
		// "OpenXcom::InterceptState" -> "InterceptState"
		size_t pos = name.rfind("::");
		if (pos != std::string::npos)
			name = name.substr(pos + 2);
	}
	else
		name = ti.name();
	std::free(demangled);
	return name;
}

static BattlescapeState* topBattle(Game* game)
{
	for (std::list<State*>::const_reverse_iterator it = game->getStates().rbegin();
		it != game->getStates().rend(); ++it)
	{
		if (BattlescapeState* bs = dynamic_cast<BattlescapeState*>(*it))
			return bs;
	}
	return 0;
}

static NewBattleState* topNewBattle(Game* game)
{
	for (std::list<State*>::const_reverse_iterator it = game->getStates().rbegin();
		it != game->getStates().rend(); ++it)
	{
		if (NewBattleState* nb = dynamic_cast<NewBattleState*>(*it))
			return nb;
	}
	return 0;
}

static BattlescapeGame* topBattleGame(Game* game)
{
	BattlescapeState* bs = topBattle(game);
	return bs ? bs->getBattleGame() : 0;
}

// B6: an InventoryState on the stack is only destroyed at the start of the
// next game cycle (Game::popState defers deletion into _deleted), which is
// AFTER LoadGameState::think / newSave replaced the SavedGame — its
// destructor then touches dangling BattleUnits (addr2line: ~InventoryState
// -> BattleUnit::getTile). Pop it (and any popups above it) here, while the
// old game data is still alive; deferred deletion then runs harmlessly.
static bool popInventoryStates(Game* game)
{
	auto hasInv = [game]() {
		for (State* st : game->getStates())
			if (dynamic_cast<InventoryState*>(st))
				return true;
		return false;
	};
	for (int guard = 0; guard < 8 && hasInv(); ++guard)
		game->popState(); // pops the top; popups above InventoryState go too
	return !hasInv();
}

// B5: fire a button's real handler chain via InteractiveSurface::handle —
// no SDL event queue involved. DOWN fires onMousePress handlers; UP fires
// onMouseRelease + onMouseClick (the dominant convention, 600+ call sites).
// If the press handler already changed the state stack (button may be
// destroyed), skip UP; if the stack only grew (popup pushed), unpress.
static bool clickButtonDirect(Game* game, InteractiveSurface* b, std::string& why)
{
	if (game->getStates().empty()) { why = "no state"; return false; }
	if (!b->hasMouseHandlers()) { why = "no mouse handler hooked"; return false; }
	State* top = game->getStates().back();
	SDL_Event ev;
	std::memset(&ev, 0, sizeof(ev));
	ev.type = SDL_MOUSEBUTTONDOWN;
	ev.button.button = SDL_BUTTON_LEFT;
	ev.button.state = SDL_PRESSED;
	ev.button.x = static_cast<Sint16>(b->getX() + b->getWidth() / 2);
	ev.button.y = static_cast<Sint16>(b->getY() + b->getHeight() / 2);
	Action down(&ev, 1.0, 1.0, 0, 0);
	size_t nBefore = game->getStates().size();
	b->handle(&down, top);
	if (game->getStates().empty()) return true; // stack emptied; button gone
	if (game->getStates().back() == top)
	{
		ev.type = SDL_MOUSEBUTTONUP;
		ev.button.state = SDL_RELEASED;
		Action up(&ev, 1.0, 1.0, 0, 0);
		b->handle(&up, top);
	}
	else if (game->getStates().size() > nBefore)
	{
		b->unpress(top); // popup pushed; button still alive, clear pressed visual
	}
	return true;
}

static std::string normBtnText(const std::string& s)
{
	size_t a = s.find_first_not_of(" \t");
	size_t z = s.find_last_not_of(" \t");
	std::string t = (a == std::string::npos) ? std::string() : s.substr(a, z - a + 1);
	for (auto& c : t) c = (char)std::toupper((unsigned char)c);
	return t;
}

static BattleUnit* findBattleUnit(SavedBattleGame* save, int id)
{
	if (!save) return 0;
	for (BattleUnit* u : *save->getUnits())
	{
		if (u->getId() == id)
			return u;
	}
	return 0;
}

void UiBridge::battleEvent(const std::string& json)
{
	_events.push_back(json);
	if (_events.size() > 300)
		_events.pop_front();
}

void UiBridge::pushBridgeEvent(SDL_Event& ev)
{
	// Tag synthetic input so the Game::run() pump can tell it apart from
	// real human input (noVNC/desktop). `which` is the same byte offset in
	// the key/button/motion members of the SDL_Event union.
	ev.key.which = static_cast<Sint8>(BRIDGE_TAG);
	SDL_PushEvent(&ev);
}

void UiBridge::noteHumanInput(bool key)
{
	if (key)
		_humanKeys++;
	else
		_humanClicks++;
	_lastHumanEpoch = static_cast<long>(time(0));
}

void UiBridge::checkPendingMove(Game* game)
{
	if (!_pendingMove.active)
		return;
	if (SDL_GetTicks() > _pendingMove.deadlineMs) // 30s wall-clock: give up, treat as failed
	{
		battleEvent("{\"type\":\"move_failed\",\"id\":" + std::to_string(_pendingMove.unitId)
			+ ",\"from\":[" + std::to_string(_pendingMove.fx) + "," + std::to_string(_pendingMove.fy)
			+ "," + std::to_string(_pendingMove.fz) + "],\"to\":[" + std::to_string(_pendingMove.tx)
			+ "," + std::to_string(_pendingMove.ty) + "," + std::to_string(_pendingMove.tz)
			+ "],\"reason\":\"timeout\"}");
		_pendingMove = PendingMove();
		return;
	}
	BattlescapeGame* bg = topBattleGame(game);
	if (!bg)
	{
		_pendingMove = PendingMove(); // battle ended / save loaded: drop silently
		return;
	}
	if (bg->isBusy())
		return; // walk or another BState still running
	SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
	BattleUnit* u = save ? findBattleUnit(save, _pendingMove.unitId) : nullptr;
	if (!u)
	{
		_pendingMove = PendingMove();
		return;
	}
	Position p = u->getPosition();
	if (p.x == _pendingMove.fx && p.y == _pendingMove.fy && p.z == _pendingMove.fz)
	{
		// game idle again but the unit never moved: engine silently aborted the walk.
		battleEvent("{\"type\":\"move_failed\",\"id\":" + std::to_string(_pendingMove.unitId)
			+ ",\"from\":[" + std::to_string(_pendingMove.fx) + "," + std::to_string(_pendingMove.fy)
			+ "," + std::to_string(_pendingMove.fz) + "],\"to\":[" + std::to_string(_pendingMove.tx)
			+ "," + std::to_string(_pendingMove.ty) + "," + std::to_string(_pendingMove.tz)
			+ "],\"reason\":\"not started\"}");
	}
	_pendingMove = PendingMove();
}

void UiBridge::handle(Game* game, const std::string& line)
{
	// Commands that work without a loaded save game; everything else would
	// dereference a null SavedGame (e.g. right after ABANDON GAME -> main menu).
	if (!game->getSavedGame() &&
		!(line == "dump" || line == "ok" || line == "busy" ||
		  line.compare(0, 5, "press") == 0 || line.compare(0, 3, "key") == 0 ||
		  line.compare(0, 7, "newgame") == 0 || line.compare(0, 5, "load ") == 0 ||
		  line.compare(0, 4, "quit") == 0))
	{
		_out += "err: no saved game (main menu?)\n";
		return;
	}

	if (line == "dump")
	{
		std::string out = "{\"states\":[";
		for (std::list<State*>::const_iterator it = game->getStates().begin();
			it != game->getStates().end(); ++it)
		{
			if (it != game->getStates().begin())
				out += ",";
			out += "\"";
			jsonEscape(stateName(*it), out);
			out += "\"";
		}
		out += "]";
		if (!game->getStates().empty())
		{
			InfoboxOKState* pop = dynamic_cast<InfoboxOKState*>(game->getStates().back());
			if (pop)
			{
				out += ",\"popup\":\"";
				jsonEscape(pop->getInfoText(), out);
				out += "\"";
			}
		}
		out += ",\"elements\":[";
		State* top = game->getStates().back();
		const std::vector<Surface*>& surfaces = top->getSurfaces();
		for (size_t i = 0; i != surfaces.size(); ++i)
		{
			Surface* s = surfaces[i];
			if (i)
				out += ",";
			const char* kind = "surface";
			std::string text;
			if (dynamic_cast<Window*>(s)) kind = "window";
			else if (TextButton* b = dynamic_cast<TextButton*>(s)) { kind = "button"; text = b->getText(); }
			else if (TextList* l = dynamic_cast<TextList*>(s))
			{
				kind = "list";
				const std::vector< std::vector<Text*> >& rows = l->textCells();
				for (size_t r = 0; r != rows.size(); ++r)
				{
					if (r)
						text += "\n";
					for (size_t c = 0; c != rows[r].size(); ++c)
					{
						if (c)
							text += "	";
						text += rows[r][c]->getText();
					}
				}
			}
			else if (Text* t = dynamic_cast<Text*>(s)) { kind = "text"; text = t->getText(); }
			else if (dynamic_cast<InteractiveSurface*>(s)) kind = "interactive";
			out += "{\"kind\":\"";
			out += kind;
			out += "\",\"x\":"; out += std::to_string(s->getX());
			out += ",\"y\":"; out += std::to_string(s->getY());
			out += ",\"w\":"; out += std::to_string(s->getWidth());
			out += ",\"h\":"; out += std::to_string(s->getHeight());
			out += ",\"vis\":"; out += (s->getVisible() && !s->getHidden()) ? "true" : "false";
			if (InteractiveSurface* iv = dynamic_cast<InteractiveSurface*>(s))
			{ out += ",\"handlers\":"; out += iv->hasMouseHandlers() ? "true" : "false"; }
			out += ",\"text\":\"";
			jsonEscape(text, out);
			out += "\"}";
		}
		out += "]}\n";
		_out += out;
		return;
	}

	if (line.compare(0, 3, "map") == 0)
	{
		BattlescapeState* bs = topBattle(game);
		SavedBattleGame* battle = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!bs || !battle)
		{
			_out += "not in battlescape\n";
			return;
		}
		bool diffMode = (line.find("diff") != std::string::npos);
		int mx = battle->getMapSizeX(), my = battle->getMapSizeY(), mz = battle->getMapSizeZ();
		int camZ = bs->getMap()->getCamera()->getCenterPosition().z;
		// Render the camera level plus every level that holds a visible unit.
		std::vector<bool> show(mz, false);
		if (camZ >= 0 && camZ < mz) show[camZ] = true;
		std::vector<BattleUnit*>* us = battle->getUnits();
		for (size_t i = 0; i < us->size(); ++i)
		{
			BattleUnit* u = (*us)[i];
			if (u->getVisible())
			{
				int uz = u->getPosition().z;
				if (uz >= 0 && uz < mz) show[uz] = true;
			}
		}
		for (int z = 0; z < mz; ++z)
		{
			if (!show[z]) continue;
			std::string grid;
			grid.reserve(mx * my);
			for (int y = 0; y < my; ++y)
			{
				for (int x = 0; x < mx; ++x)
				{
					Position p(x, y, z);
					Tile* t = battle->getTile(p);
					char c = ' ';
					if (t && (t->isDiscovered(O_FLOOR) || t->isDiscovered(O_OBJECT)))
					{
						MapData* floor = t->getMapData(O_FLOOR);
						MapData* obj = t->getMapData(O_OBJECT);
						MapData* w1 = t->getMapData(O_WESTWALL);
						MapData* w2 = t->getMapData(O_NORTHWALL);
						if (floor) c = '.';
						if (obj) c = 'o';
						if ((w1 && w1->getBigWall() > 0) || (w2 && w2->getBigWall() > 0)) c = '#';
						if ((floor && floor->isDoor()) || (obj && obj->isDoor())) c = '+';
						if (t->getSmoke() > 0) c = '~';
						if (t->getFire() > 0) c = '*';
						BattleUnit* u = t->getUnit();
						if (u && u->getVisible() && u->getPosition() == p)
						{
							switch (u->getFaction())
							{
								case FACTION_PLAYER: c = 'S'; break;
								case FACTION_HOSTILE: c = 'A'; break;
								default: c = 'N'; break;
							}
						}
					}
					grid += c;
				}
			}
			std::string& prev = _lastMaps[z];
			if (!diffMode || prev.size() != grid.size())
			{
				prev = grid;
				_out += "--- z=" + std::to_string(z) + " (" + std::to_string(mx) + "x" + std::to_string(my) + ") ---\n";
				for (int y = 0; y < my; ++y)
				{
					_out.append(grid, y * mx, mx);
					_out += '\n';
				}
			}
			else
			{
				std::string d;
				for (int i = 0; i < mx * my; ++i)
				{
					if (grid[i] != prev[i])
					{
						if (!d.empty()) d += ' ';
						d += std::to_string(i % mx) + "," + std::to_string(i / mx) + "=" + grid[i];
					}
				}
				prev = grid;
				_out += "diff z=" + std::to_string(z) + ": " + (d.empty() ? std::string("none") : d) + "\n";
			}
		}
		return;
	}

	if ((line.compare(0, 6, "screen") == 0 && line.compare(0, 9, "screenpos") != 0)
		|| line.compare(0, 5, "focus") == 0)
	{
		int id = -1;
		if (std::sscanf(line.c_str(), "%*s %d", &id) != 1)
		{
			_out += "bad id\n";
			return;
		}
		BattlescapeState* bs = topBattle(game);
		SavedBattleGame* battle = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!bs || !battle)
		{
			_out += "not in battlescape\n";
			return;
		}
		BattleUnit* u = 0;
		std::vector<BattleUnit*>* units = battle->getUnits();
		for (size_t i = 0; i < units->size(); ++i)
		{
			if ((*units)[i]->getId() == id) { u = (*units)[i]; break; }
		}
		if (!u)
		{
			_out += "no unit\n";
			return;
		}
		Camera* cam = bs->getMap()->getCamera();
		if (line[0] == 'f')
		{
			cam->centerOnPosition(u->getPosition());
			_out += "ok\n";
			return;
		}
		Position sp;
		cam->convertMapToScreen(u->getPosition(), &sp);
		Position off = cam->getMapOffset();
		_out += "{\"x\":" + std::to_string(sp.x + off.x) + ",\"y\":" + std::to_string(sp.y + off.y) + "}\n";
		return;
	}

	if (line.compare(0, 9, "screenpos") == 0)
	{
		int x = 0, y = 0, z = 0;
		if (std::sscanf(line.c_str(), "%*s %d %d %d", &x, &y, &z) != 3)
		{
			_out += "bad pos\n";
			return;
		}
		BattlescapeState* bs = topBattle(game);
		if (!bs)
		{
			_out += "not in battlescape\n";
			return;
		}
		Position sp;
		Camera* cam2 = bs->getMap()->getCamera();
		cam2->convertMapToScreen(Position(x, y, z), &sp);
		Position off = cam2->getMapOffset();
		_out += "{\"x\":" + std::to_string(sp.x + off.x) + ",\"y\":" + std::to_string(sp.y + off.y) + "}\n";
		return;
	}

	if (line.compare(0, 5, "units") == 0)
	{
		static const char* statusNames[] = { "STANDING", "WALKING", "FLYING", "TURNING", "AIMING", "COLLAPSING", "DEAD", "UNCONSCIOUS", "PANICKING", "BERSERK", "IGNORE" };
		static const char* factionNames[] = { "PLAYER", "HOSTILE", "NEUTRAL" };
		SavedBattleGame* battle = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!battle)
		{
			_out += "{\"units\":[]}\n";
			return;
		}
		Language* lang = game->getLanguage();
		std::vector<BattleUnit*>* units = battle->getUnits();
		std::string out = "{\"units\":[";
		for (size_t i = 0; i < units->size(); ++i)
		{
			BattleUnit* u = (*units)[i];
			if (u->getStatus() >= STATUS_IGNORE_ME)
				continue;
			if (out.back() != '[') out += ",";
			Position p = u->getPosition();
			out += "{\"id\":" + std::to_string(u->getId());
			out += ",\"name\":\""; jsonEscape(u->getName(lang), out);
			out += "\",\"faction\":\"";
			int f = u->getFaction();
			out += factionNames[f <= FACTION_NEUTRAL ? f : 0];
			out += "\",\"status\":\"";
			int st = u->getStatus();
			out += statusNames[st <= STATUS_IGNORE_ME ? st : 0];
			out += "\",\"hp\":" + std::to_string(u->getHealth());
			out += ",\"stun\":" + std::to_string(u->getStunlevel());
			out += ",\"energy\":" + std::to_string(u->getEnergy());
			out += ",\"tu\":" + std::to_string(u->getTimeUnits());
			out += ",\"kneeled\":" + std::to_string(u->isKneeled() ? 1 : 0);
			out += ",\"morale\":" + std::to_string(u->getMorale());
			out += ",\"rank\":" + std::to_string(u->getRankInt());
			out += ",\"wounds\":" + std::to_string(u->getFatalWounds());
			{
				BattleItem* rh = u->getRightHandWeapon();
				BattleItem* lh = u->getLeftHandWeapon();
				out += ",\"rh\":\"";
				jsonEscape(rh ? rh->getRules()->getType() : std::string("-"), out);
				out += "\",\"lh\":\"";
				jsonEscape(lh ? lh->getRules()->getType() : std::string("-"), out);
				out += "\"";
			}
			{
				out += ",\"inv\":[";
				for (BattleItem* bi : *u->getInventory())
				{
					if (out.back() != '[') out += ",";
					std::string slotName = "?";
					if (bi->getSlot())
					{
						for (const std::string& invName : game->getMod()->getInvsList())
						{
							if (game->getMod()->getInventory(invName) == bi->getSlot())
							{
								slotName = invName;
								break;
							}
						}
					}
					out += "\"";
					jsonEscape(bi->getRules()->getType() + "@" + slotName, out);
					out += "\"";
				}
				out += "]";
			}
			out += ",\"x\":" + std::to_string(p.x);
			out += ",\"y\":" + std::to_string(p.y);
			out += ",\"z\":" + std::to_string(p.z) + "}";
		}
		out += "]}\n";
		_out += out;
		return;
	}

	if (line.compare(0, 8, "spawnufo") == 0)
	{
		// test helper: spawn a target ufo at 0,0: spawnufo [CRASHED|LANDED]
		char buf[32] = {0};
		if (std::sscanf(line.c_str(), "%*s %31s", buf) != 1)
			std::strcpy(buf, "CRASHED");
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		const RuleUfo* ru = 0;
		const char* tries[] = { "STR_MEDIUM_SCOUT", "STR_SMALL_SCOUT", "STR_LARGE_SCOUT", "STR_BATTLESHIP" };
		for (const char* t : tries) if ((ru = game->getMod()->getUfo(t))) break;
		if (!ru) { _out += "err: no ufo rule found\n"; return; }
		Ufo* u = new Ufo(ru, sg->getId("STR_UFO_UNIQUE"));
		u->setId(sg->getId("STR_UFO"));
		// motor kovani: her ufo'nun mission'i olmali (time30Minutes getMission() sansiz deref eder)
		const RuleAlienMission* ram = 0;
		const char* mtries[] = { "STR_ALIEN_RESEARCH", "STR_ALIEN_HARVEST", "STR_ALIEN_TERROR" };
		for (const char* t : mtries) if ((ram = game->getMod()->getAlienMission(t))) break;
		const UfoTrajectory* traj = game->getMod()->getUfoTrajectory("P0");
		if (!ram) { _out += std::string("err: no mission rule (") + mtries[0] + ")\n"; delete u; return; }
		if (!traj) { _out += "err: no P0 trajectory\n"; delete u; return; }
		AlienMission* m = new AlienMission(*ram);
		m->setId(sg->getId("STR_ALIEN_MISSION"));
		m->setRace("STR_SECTOID");
		m->setInterrupted(true); // wave spawn'i durdurur; mission sadece getMission() deref'ini karsilar
		sg->getAlienMissions().push_back(m);
		u->setMissionInfo(m, traj);
		u->setStatus(std::string(buf) == "LANDED" ? Ufo::LANDED : Ufo::CRASHED);
		// detected=false: missionsiz ufo popup'ta getMission() null -> crash olur
		u->setSecondsRemaining(30 * 24 * 3600); // 30 gunluk kaza alani omru (yoksa aninda decay)
		sg->getUfos()->push_back(u);
		_out += "ok spawned ufo id=" + std::to_string(u->getId()) + " status=" + buf + "\n";
		return;
	}
	if (line.compare(0, 9, "movecraft") == 0)
	{
		// test helper: teleport a craft to lat,lon (keeps destination).
		// usage: movecraft <craftId> <lat,lon>
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		int cid = -1; double la = 999, lo = 999;
		if (std::sscanf(line.c_str(), "%*s %d %lf,%lf", &cid, &la, &lo) != 3 || cid < 0)
		{
			_out += "err: usage movecraft <craftId> <lat,lon>\n";
			return;
		}
		for (Base* b : *sg->getBases())
		for (Craft* c : *b->getCrafts())
		{
			if (c->getId() == cid)
			{
				c->setLatitude(la * M_PI / 180.0);
				c->setLongitude(lo * M_PI / 180.0);
				_out += "ok moved craft id=" + std::to_string(cid) + " to " + std::to_string(la) + "," + std::to_string(lo) + "\n";
				return;
			}
		}
		_out += "err: no craft with that id\n";
		return;
	}
	if (line.compare(0, 9, "spotbase ") == 0)
	{
		// test helper: mark an alien base discovered so crafts can assault it.
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		int bid = -1;
		if (std::sscanf(line.c_str(), "%*s %d", &bid) != 1 || bid < 0)
		{
			_out += "err: usage spotbase <baseId>\n";
			return;
		}
		for (AlienBase* ab : *sg->getAlienBases())
		{
			if (ab->getId() == bid)
			{
				ab->setDiscovered(true);
				_out += "ok spotted alienbase id=" + std::to_string(bid) + "\n";
				return;
			}
		}
		_out += "err: no alienbase with that id\n";
		return;
	}
	if (line.compare(0, 10, "spawnbase ") == 0)
	{
		// test helper: spawn an alien base with the given deployment at a random spot.
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		std::string depName = line.substr(10);
		while (!depName.empty() && depName.back() == '\r') depName.pop_back();
		double plat = 999, plon = 999;
		char depbuf[64] = "";
		if (std::sscanf(depName.c_str(), "%63s %lf,%lf", depbuf, &plat, &plon) >= 1)
			depName = depbuf;
		const AlienDeployment* dep = game->getMod()->getDeployment(depName, false);
		if (!dep)
		{
			_out += "err: no deployment '" + depName + "' | deployments:";
			for (const std::string& dn : game->getMod()->getDeploymentsList()) _out += " " + dn;
			_out += "\n";
			return;
		}
		AlienBase* ab = new AlienBase(const_cast<AlienDeployment*>(dep), sg->getMonthsPassed());
		if (plat > -90.0 && plat < 90.0 && plon > -0.001 && plon < 360.0)
		{
			ab->setLatitude(plat * M_PI / 180.0);
			ab->setLongitude(plon * M_PI / 180.0);
		}
		else
		{
			ab->setLatitude(RNG::generate(-80, 80) * M_PI / 180.0);
			ab->setLongitude(RNG::generate(0, 359) * M_PI / 180.0);
		}
		std::string raceName = dep->getRace();
		if (!game->getMod()->getAlienRace(raceName) && !game->getMod()->getAlienRacesList().empty())
			raceName = game->getMod()->getAlienRacesList().front();
		ab->setAlienRace(raceName);
		sg->getAlienBases()->push_back(ab);
		_out += "ok alienbase id=" + std::to_string(ab->getId()) + " dep=" + dep->getType() + " race=" + raceName + " latlon=" + std::to_string(ab->getLatitude()) + "," + std::to_string(ab->getLongitude()) + "\n";
		return;
	}
	if (line.compare(0, 11, "spawnterror") == 0)
	{
		// test helper: spawn a terror mission site at 0,0 (T34 barrage target).
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		const RuleAlienMission* ram = game->getMod()->getAlienMission("STR_ALIEN_TERROR");
		if (!ram) { _out += "err: no STR_ALIEN_TERROR mission rule\n"; return; }
		const AlienDeployment* dep = game->getMod()->getDeployment(ram->getSiteType());
		if (!dep && ram->getSiteType().empty())
		{
			// XCF-converted rules leave siteType empty; vanilla spawns sites via
			// the mission area's texture randomDeployment (AlienMission.cpp:1434).
			Texture* tex = game->getMod()->getGlobe() ? game->getMod()->getGlobe()->getTexture(0) : 0;
			if (tex) dep = game->getMod()->getDeployment(tex->getRandomDeployment());
			if (!dep) dep = game->getMod()->getDeployment("STR_TERROR_MISSION"); // vanilla terror deployment name
		}
		if (!dep) { _out += "err: no deployment for site type '" + ram->getSiteType() + "' | tex0:";
			Texture* t0 = game->getMod()->getGlobe() ? game->getMod()->getGlobe()->getTexture(0) : 0;
			_out += t0 ? (" rd='" + t0->getRandomDeployment() + "'") : " none";
			_out += " | deployments:";
			for (const std::string& dn : game->getMod()->getDeploymentsList()) _out += " " + dn;
			_out += "\n"; return; }
		MissionSite* s = new MissionSite(ram, dep, 0);
		s->setLongitude(0.0);
		s->setLatitude(0.0);
		s->setId(sg->getId(dep->getMarkerName()));
		s->setSecondsRemaining(30 * 24 * 3600);
		s->setAlienRace("STR_SECTOID");
		s->setTexture(0);
		s->setDetected(true);
		s->setCity("TESTVILLE");
		sg->getMissionSites()->push_back(s);
		_out += "ok spawned terror site id=" + std::to_string(s->getId()) + " siteType=" + ram->getSiteType() + "\n";
		return;
	}
	if (line.compare(0, 6, "engage") == 0)
	{
		// test helper: launch a ready craft at a mission site, engine-level
		// (same effect as ConfirmDestinationState OK: setDestination + STR_OUT).
		// usage: engage <targetId> [craftName]  (mission site OR alien base)
		int sid = -1;
		char cname[64] = "";
		int got = std::sscanf(line.c_str(), "%*s %d %63s", &sid, cname);
		if (got < 1 || sid < 0)
		{
			_out += "err: usage engage <targetId> [craftName]\n";
			return;
		}
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		MissionSite* site = 0;
		for (MissionSite* m : *sg->getMissionSites())
			if (m->getId() == sid) { site = m; break; }
		Target* target = site;
		if (!target)
		{
			for (AlienBase* ab : *sg->getAlienBases())
				if (ab->getId() == sid) { target = ab; break; }
		}
		if (!target) { _out += "err: no target with that id\n"; return; }
		for (Base* b : *sg->getBases())
		{
			for (Craft* c : *b->getCrafts())
			{
				if (got >= 2 && std::string(cname) != c->getName(game->getLanguage()))
					continue;
				if (got < 2 && c->getStatus() != "STR_READY")
					continue;
				c->setDestination(target);
				c->setStatus("STR_OUT");
				_out += "ok engaged " + c->getName(game->getLanguage()) + " -> target id=" + std::to_string(sid) + "\n";
				return;
			}
		}
		_out += "err: no matching ready craft\n";
		return;
	}
	if (line.compare(0, 7, "spotufo") == 0)
	{
		// test helper: mark a ufo detected so it appears on the globe: spotufo <targetId>
		int tid = -1;
		if (std::sscanf(line.c_str(), "%*s %d", &tid) != 1 || tid < 0)
		{
			_out += "err: usage spotufo <targetId>\n";
			return;
		}
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		for (Ufo* u : *sg->getUfos())
			if (u->getId() == tid) { u->setDetected(true); _out += "ok spotted id=" + std::to_string(tid) + "\n"; return; }
		_out += "err: no ufo with that id\n";
		return;
	}
	if (line.compare(0, 7, "bombard") == 0)
	{
		// T34: fire a missile-defense barrage (bridge hook for the InterceptState button).
		int tid = -1;
		if (std::sscanf(line.c_str(), "%*s %d", &tid) != 1 || tid < 0)
		{
			_out += "err: usage bombard <targetId>\n";
			return;
		}
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		Target* tgt = 0;
		for (Ufo* u : *sg->getUfos())
			if (u->getId() == tid && (u->getStatus() == Ufo::CRASHED || u->getStatus() == Ufo::LANDED)) { tgt = u; break; }
		if (!tgt)
			for (MissionSite* m : *sg->getMissionSites())
				if (m->getId() == tid) { tgt = m; break; }
		if (!tgt) { _out += "err: no crashed/landed ufo or site with that id\n"; return; }
		BaseFacility* best = 0;
		for (Base* b : *sg->getBases())
			for (BaseFacility* f : *b->getFacilities())
				if (f->getRules()->getBombardmentShots() > 0 && f->getBuildTime() == 0 && f->getBombardmentLeft() > 0)
					if (!best || f->getBombardmentLeft() > best->getBombardmentLeft()) best = f;
		if (!best) { _out += "err: no bombardment shots left\n"; return; }
		best->setBombardmentLeft(best->getBombardmentLeft() - 1);
		int rounds = best->getRules()->getBombardmentRounds();
		tgt->addBombardmentRounds(rounds > 0 ? rounds : 6);
		_out += "ok target=" + std::to_string(tgt->getId()) + " barrage=" + std::to_string(tgt->getBombardmentRounds()) + " left=" + std::to_string(best->getBombardmentLeft()) + "\n";
		return;
	}
	if (line.compare(0, 4, "date") == 0)
	{
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no savedgame\n"; return; }
		_out += "ok turn=" + std::to_string(sg->getMonthsPassed()) + "\n";
		return;
	}
	if (line.compare(0, 10, "baseitems") == 0)
	{
		// Geoscape: dump every base's stored items (name -> type:qty lines).
		SavedGame* sg = game->getSavedGame();
		if (!sg || sg->getBases()->empty()) { _out += "err: no bases\n"; return; }
		std::string out = "{\"bases\":[";
		for (size_t bi = 0; bi < sg->getBases()->size(); ++bi)
		{
			Base* b = (*sg->getBases())[bi];
			if (bi) out += ",";
			out += "{\"name\":\""; jsonEscape(b->getName(), out);
			out += "\",\"facilities\":[";
			bool firstF = true;
			for (BaseFacility* f : *b->getFacilities())
			{
				if (!firstF) out += ",";
				firstF = false;
				out += "\"";
				jsonEscape(f->getRules()->getType(), out);
				out += "\"";
			}
			out += "],\"barrage\":[";
			bool firstB = true;
			for (BaseFacility* f : *b->getFacilities())
			{
				if (f->getRules()->getBombardmentShots() <= 0) continue;
				if (!firstB) out += ",";
				firstB = false;
				out += "{\"type\":\"";
				jsonEscape(f->getRules()->getType(), out);
				out += "\",\"left\":" + std::to_string(f->getBombardmentLeft());
				out += ",\"buildTime\":" + std::to_string(f->getBuildTime()) + "}";
			}
			out += "],\"items\":[";
			const std::map<const RuleItem*, int>* c = b->getStorageItems()->getContents();
			bool first = true;
			for (const auto& kv : *c)
			{
				if (kv.second <= 0) continue;
				if (!first) out += ",";
				first = false;
				out += "{\"item\":\""; jsonEscape(kv.first->getType(), out);
				out += "\",\"qty\":" + std::to_string(kv.second) + "}";
			}
			out += "]}";
		}
		out += "]}\n";
		_out += out;
		return;
	}

	if (line.compare(0, 6, "ground") == 0)
	{
		// list items on a tile: ground <x> <y> <z>
		int x = 0, y = 0, z = 0;
		if (std::sscanf(line.c_str(), "%*s %d %d %d", &x, &y, &z) != 3)
		{
			_out += "err: usage ground <x> <y> <z>\n";
			return;
		}
		SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!save) { _out += "err: no battle\n"; return; }
		Tile* t = save->getTile(Position(x, y, z));
		if (!t) { _out += "err: no tile\n"; return; }
		std::string out = "[";
		for (BattleItem* bi : *t->getInventory())
		{
			if (out.size() > 1) out += ",";
			out += "{\"item\":\"";
			jsonEscape(bi->getRules()->getType(), out);
			out += "\",\"unit\":" + std::to_string(bi->getUnit() ? bi->getUnit()->getId() : 0) + "}";
		}
		out += "]\n";
		_out += out;
		return;
	}

	if (line.compare(0, 6, "addfac") == 0)
	{
		// test helper: add a facility to base 0: addfac <TYPE>
		char buf[128] = {0};
		if (std::sscanf(line.c_str(), "%*s %127s", buf) != 1)
		{
			_out += "err: usage addfac <TYPE>\n";
			return;
		}
		SavedGame* sg = game->getSavedGame();
		if (!sg || sg->getBases()->empty()) { _out += "err: no bases\n"; return; }
		Base* b = (*sg->getBases())[0];
		RuleBaseFacility* rule = game->getMod()->getBaseFacility(buf);
		if (!rule) { _out += std::string("err: no facility rule ") + buf + "\n"; return; }
		BaseFacility* f = new BaseFacility(rule, b);
		// Test helper convenience: bombardment batteries start with a full
		// monthly shot load (normally refilled by the monthly geoscape tick).
		if (rule->getBombardmentShots() > 0)
			f->setBombardmentLeft(rule->getBombardmentShots());
		b->getFacilities()->push_back(f);
		_out += "ok added " + std::string(rule->getType()) + "\n";
		return;
	}

	if (line == "pow")
	{
		// List all POW soldiers across all bases
		SavedGame* sg = game->getSavedGame();
		if (!sg || sg->getBases()->empty()) { _out += "err: no bases\n"; return; }
		std::string out = "{\"pow\":[";
		bool first = true;
		for (size_t bi = 0; bi < sg->getBases()->size(); ++bi)
		{
			Base* b = (*sg->getBases())[bi];
			for (Soldier* s : *b->getSoldiers())
			{
				if (s->isPow())
				{
					if (!first) out += ",";
					first = false;
					std::string nm;
					jsonEscape(s->getName(), nm);
					out += "{\"id\":" + std::to_string(s->getId());
					out += ",\"name\":\"" + nm + "\"";
					out += ",\"base\":\""; jsonEscape(b->getName(), out); out += "\"";
					std::string heldBy = "null";
					for (AlienBase* ab : *sg->getAlienBases())
					{
						const auto& pows = ab->getPowSoldiers();
						if (std::find(pows.begin(), pows.end(), s->getId()) != pows.end())
						{
							if (ab->getDeployment())
							{
								std::string depType;
								jsonEscape(ab->getDeployment()->getType(), depType);
								heldBy = "\"" + depType + "\"";
							}
							break;
						}
					}
					out += ",\"heldBy\":" + heldBy + "}";
				}
			}
		}
		out += "]}";
		_out += out + "\n";
		return;
	}

	if (line.compare(0, 7, "setpow ") == 0)
	{
		// Test hook: mark a soldier as POW by ID
		int soldierId = 0;
		if (std::sscanf(line.c_str(), "%*s %d", &soldierId) != 1 || soldierId <= 0)
		{
			_out += "err: usage setpow <soldierId>\n";
			return;
		}
		SavedGame* sg = game->getSavedGame();
		if (!sg) { _out += "err: no saved game\n"; return; }
		Soldier* s = sg->getSoldier(soldierId);
		if (!s || std::find(sg->getDeadSoldiers()->begin(), sg->getDeadSoldiers()->end(), s) != sg->getDeadSoldiers()->end())
		{
			_out += "err: soldier not found\n";
			return;
		}
		if (s->isPow())
		{
			_out += "err: already pow\n";
		}
		else
		{
			s->setPow(true);
			s->setCraft(0);
			sg->assignPowSoldier(s);
			std::string nm2;
			jsonEscape(s->getName(), nm2);
			_out += "ok pow id=" + std::to_string(soldierId) + " name=" + nm2 + "\n";
		}
		return;
	}

	if (line.compare(0, 8, "missions") == 0)
	{
		static const char* ufoStatus[] = { "FLYING", "LANDED", "CRASHED", "DESTROYED", "IGNORE" };
		SavedGame* save = game->getSavedGame();
		Language* lang = game->getLanguage();
		std::string out = "{\"date\":\"";
		out += save->getTime()->getMonthString();
		out += " ";
		out += std::to_string(save->getTime()->getDay());
		out += " ";
		out += std::to_string(save->getTime()->getYear());
		out += "\",\"bases\":[";
		for (size_t i = 0; i < save->getBases()->size(); ++i)
		{
			Base* b = (*save->getBases())[i];
			if (i) out += ",";
			out += "{\"name\":\""; jsonEscape(b->getName(), out);
			out += "\",\"lat\":" + std::to_string(b->getLatitude());
			out += ",\"lon\":" + std::to_string(b->getLongitude()) + "}";
		}
		out += "],\"ufos\":[";
		for (size_t i = 0; i < save->getUfos()->size(); ++i)
		{
			Ufo* u = (*save->getUfos())[i];
			if (u->getStatus() >= Ufo::IGNORE_ME || !u->getDetected())
				continue;
			if (out.back() != '[') out += ",";
			out += "{\"id\":" + std::to_string(u->getId());
			out += ",\"name\":\""; jsonEscape(u->getName(lang), out);
			out += "\",\"status\":\"";
			out += ufoStatus[u->getStatus() <= Ufo::DESTROYED ? u->getStatus() : Ufo::DESTROYED];
			out += "\",\"lat\":" + std::to_string(u->getLatitude());
			out += ",\"lon\":" + std::to_string(u->getLongitude());
			out += ",\"barrage\":" + std::to_string(u->getBombardmentRounds());
			if (u->getMission()) out += ",\"mission\":" + std::to_string(u->getMission()->getId());
			out += "}";
		}
		out += "],\"sites\":[";
		for (size_t i = 0; i < save->getMissionSites()->size(); ++i)
		{
			MissionSite* m = (*save->getMissionSites())[i];
			if (i) out += ",";
			out += "{\"id\":" + std::to_string(m->getId());
			out += ",\"name\":\""; jsonEscape(m->getName(lang), out);
			out += "\",\"type\":\""; jsonEscape(m->getType(), out);
			out += "\",\"lat\":" + std::to_string(m->getLatitude());
			out += ",\"lon\":" + std::to_string(m->getLongitude());
			out += ",\"barrage\":" + std::to_string(m->getBombardmentRounds()) + "}";
		}
		out += "],\"craft\":[";
		for (size_t bi = 0; bi < save->getBases()->size(); ++bi)
		{
			Base* b = (*save->getBases())[bi];
			std::vector<Craft*>* bcraft = b->getCrafts();
			for (size_t i = 0; i < bcraft->size(); ++i)
			{
				Craft* cr = (*bcraft)[i];
				if (i || bi) out += ",";
				out += "{\"name\":\""; jsonEscape(cr->getName(lang), out);
				out += "\",\"status\":\""; out += cr->getStatus();
				out += "\",\"fuel\":" + std::to_string(cr->getFuel());
				out += ",\"fuelMax\":" + std::to_string(cr->getFuelMax());
				out += ",\"lat\":" + std::to_string(cr->getLatitude());
				out += ",\"lon\":" + std::to_string(cr->getLongitude());
				if (cr->getBase()) { out += ",\"base\":\""; jsonEscape(cr->getBase()->getName(), out); out += "\""; }
				out += "}";
			}
		}
		out += "]}\n";
		_out += out;
		return;
	}

	if (line.compare(0, 6, "rclick") == 0)
	{
		int x = 0, y = 0;
		if (std::sscanf(line.c_str(), "rclick %d %d", &x, &y) == 2)
		{
			SDL_Event ev;
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEMOTION;
			ev.motion.x = static_cast<Sint16>(x);
			ev.motion.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONDOWN;
			ev.button.button = SDL_BUTTON_RIGHT;
			ev.button.state = SDL_PRESSED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONUP;
			ev.button.button = SDL_BUTTON_RIGHT;
			ev.button.state = SDL_RELEASED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			_out += "ok\n";
		}
		else
			_out += "err: usage rclick <x> <y>\n";
		return;
	}

	if (line.compare(0, 5, "click") == 0)
	{
		int x = 0, y = 0;
		if (std::sscanf(line.c_str(), "click %d %d", &x, &y) == 2)
		{
			SDL_Event ev;
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEMOTION;
			ev.motion.x = static_cast<Sint16>(x);
			ev.motion.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONDOWN;
			ev.button.button = SDL_BUTTON_LEFT;
			ev.button.state = SDL_PRESSED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONUP;
			ev.button.button = SDL_BUTTON_LEFT;
			ev.button.state = SDL_RELEASED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			_out += "ok\n";
		}
		else
			_out += "err: usage click <x> <y>\n";
		return;
	}

	if (line.compare(0, 3, "key") == 0)
	{
		std::string name = line.substr(3);
		while (!name.empty() && name.front() == ' ')
			name.erase(0, 1);
		SDLKey sym = SDLK_UNKNOWN;
		Uint16 uni = 0;
		if (name == "return") sym = SDLK_RETURN;
		else if (name == "escape") sym = SDLK_ESCAPE;
		else if (name == "space") { sym = SDLK_SPACE; uni = ' '; }
		else if (name == "tab") sym = SDLK_TAB;
		else if (name == "backspace") sym = SDLK_BACKSPACE;
		else if (name == "home") sym = SDLK_HOME;
		else if (name == "end") sym = SDLK_END;
		else if (name == "pageup") sym = SDLK_PAGEUP;
		else if (name == "pagedown") sym = SDLK_PAGEDOWN;
		else if (name == "delete") sym = SDLK_DELETE;
		else if (name == "up") sym = SDLK_UP;
		else if (name == "down") sym = SDLK_DOWN;
		else if (name == "left") sym = SDLK_LEFT;
		else if (name == "right") sym = SDLK_RIGHT;
		else if (name.size() == 1 && name[0] >= 'a' && name[0] <= 'z')
		{
			sym = static_cast<SDLKey>(SDLK_a + (name[0] - 'a'));
			uni = static_cast<Uint16>(name[0]);
		}
		else if (name.size() == 1 && name[0] >= '0' && name[0] <= '9')
		{
			sym = static_cast<SDLKey>(SDLK_0 + (name[0] - '0'));
			uni = static_cast<Uint16>(name[0]);
		}
		if (sym == SDLK_UNKNOWN)
		{
			_out += "bad key\n";
			return;
		}
		SDL_Event ev;
		std::memset(&ev, 0, sizeof(ev));
		ev.type = SDL_KEYDOWN;
		ev.key.keysym.sym = sym;
		ev.key.keysym.unicode = uni;
		pushBridgeEvent(ev);
		std::memset(&ev, 0, sizeof(ev));
		ev.type = SDL_KEYUP;
		ev.key.keysym.sym = sym;
		pushBridgeEvent(ev);
		_out += "ok\n";
		return;
	}

	// ---- high-level battlescape commands (engine entry points, no UI mimicry) ----

	if (line.compare(0, 5, "human") == 0)
	{
		// Human-input watchdog: idle_s = seconds since last untagged click
		// or keypress (-1 = none since startup). Check before driving.
		long idle = _lastHumanEpoch ? (static_cast<long>(time(0)) - _lastHumanEpoch) : -1;
		_out += "{\"e\":\"human\",\"idle_s\":" + std::to_string(idle) +
			",\"clicks\":" + std::to_string(_humanClicks) +
			",\"keys\":" + std::to_string(_humanKeys) + "}\n";
		return;
	}
	if (line.compare(0, 4, "busy") == 0)
	{
		if (!game->getStates().empty() && dynamic_cast<InfoboxOKState*>(game->getStates().back()))
		{ _out += "busy: popup\n"; return; }
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		_out += bg->isBusy() ? "busy: yes\n" : "busy: no\n";
		return;
	}

	if (line == "ok")
	{
		if (game->getStates().empty()) { _out += "err: no state\n"; return; }
		State* top = game->getStates().back();
		const std::vector<Surface*>& surfaces = top->getSurfaces();
		TextButton* target = 0;
		TextButton* first = 0;
		for (size_t i = 0; i != surfaces.size(); ++i)
		{
			TextButton* b = dynamic_cast<TextButton*>(surfaces[i]);
			if (!b || !b->getVisible() || b->getHidden())
				continue;
			if (!first)
				first = b;
			std::string t = b->getText();
			for (auto& c : t) c = (char)std::toupper((unsigned char)c);
			if (t == "OK") { target = b; break; }
		}
		if (!target)
			target = first;
		if (target)
		{
			std::string why;
			if (clickButtonDirect(game, target, why)) { _out += "ok\n"; return; }
			if (why != "no mouse handler hooked") { _out += "err: " + why + "\n"; return; }
			// legacy fallback: SDL event push (widgets with no hooked handler)
			int x = target->getX() + target->getWidth() / 2;
			int y = target->getY() + target->getHeight() / 2;
			SDL_Event ev;
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEMOTION;
			ev.motion.x = static_cast<Sint16>(x);
			ev.motion.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONDOWN;
			ev.button.button = SDL_BUTTON_LEFT;
			ev.button.state = SDL_PRESSED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONUP;
			ev.button.button = SDL_BUTTON_LEFT;
			ev.button.state = SDL_RELEASED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			pushBridgeEvent(ev);
			_out += "ok\n";
			return;
		}
		_out += "err: no visible button\n";
		return;
	}

	// ---- B5: click-free button triggers (direct handler, no SDL events) ----
	if (line.compare(0, 6, "press ") == 0)
	{
		if (game->getStates().empty()) { _out += "err: no state\n"; return; }
		std::string w = normBtnText(line.substr(6));
		if (w.empty()) { _out += "err: empty button text\n"; return; }
		State* top = game->getStates().back();
		const std::vector<Surface*>& surfaces = top->getSurfaces();
		TextButton* exact = 0;
		TextButton* sub = 0;
		int matches = 0;
		for (size_t i = 0; i != surfaces.size(); ++i)
		{
			TextButton* b = dynamic_cast<TextButton*>(surfaces[i]);
			if (!b || !b->getVisible() || b->getHidden())
				continue;
			std::string t = normBtnText(b->getText());
			if (t == w) { exact = b; break; }
			if (t.find(w) != std::string::npos)
			{
				matches++;
				if (!sub) sub = b;
			}
		}
		TextButton* target = exact ? exact : sub;
		if (!target) { _out += "err: no button matching '" + line.substr(6) + "'\n"; return; }
		std::string label = target->getText(); // capture BEFORE click (state may pop)
		std::string why;
		if (!clickButtonDirect(game, target, why)) { _out += "err: " + why + "\n"; return; }
		_out += "ok: pressed '" + label + "'";
		if (!exact && matches > 1) _out += " (" + std::to_string(matches) + " substring matches, took first)";
		_out += "\n";
		return;
	}

	if (line.compare(0, 9, "activate ") == 0)
	{
		if (game->getStates().empty()) { _out += "err: no state\n"; return; }
		int n = std::atoi(line.c_str() + 9);
		State* top = game->getStates().back();
		const std::vector<Surface*>& surfaces = top->getSurfaces();
		if (n < 0 || static_cast<size_t>(n) >= surfaces.size())
		{ _out += "err: element index out of range (0.." + std::to_string(surfaces.size() - 1) + ")\n"; return; }
		InteractiveSurface* b = dynamic_cast<InteractiveSurface*>(surfaces[n]);
		if (!b) { _out += "err: element " + std::to_string(n) + " is not interactive\n"; return; }
		if (!b->getVisible() || b->getHidden()) { _out += "err: button hidden\n"; return; }
		std::string label;
		if (TextButton* tb = dynamic_cast<TextButton*>(b)) label = tb->getText();
		else label = "icon-button";
		std::string why;
		if (!clickButtonDirect(game, b, why)) { _out += "err: " + why + "\n"; return; }
		_out += "ok: activated [" + std::to_string(n) + "] '" + label + "'\n";
		return;
	}

	if (line.compare(0, 7, "endturn") == 0)
	{
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		bg->requestEndTurn(false);
		_out += "ok\n";
		return;
	}

	if (line.compare(0, 12, "killhostiles") == 0)
	{
		SavedBattleGame* battle = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!battle) { _out += "not in battlescape\n"; return; }
		int n = 0;
		for (BattleUnit* u : *battle->getUnits())
		{
			if (u->getFaction() == FACTION_HOSTILE && u->getStatus() < STATUS_IGNORE_ME)
			{
				u->instaKill();
				++n;
			}
		}
		_out += "ok killed " + std::to_string(n) + "\n";
		return;
	}

	if (line.compare(0, 6, "events") == 0)
	{
		int n = 20;
		if (line.size() > 7)
			std::sscanf(line.c_str(), "events %d", &n);
		if (n < 1) n = 1;
		if (n > 300) n = 300;
		int total = static_cast<int>(_events.size());
		int start = total > n ? total - n : 0;
		for (int i = start; i < total; ++i)
			_out += _events[i] + "\n";
		if (total == 0)
			_out += "(no events)\n";
		return;
	}

	if (line.compare(0, 4, "sel ") == 0)
	{
		int id = 0;
		if (std::sscanf(line.c_str(), "sel %d", &id) != 1)
		{
			_out += "err: usage sel <unitId>\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		BattleUnit* u = findBattleUnit(game->getSavedGame()->getSavedBattle(), id);
		if (!u) { _out += "err: no such unit\n"; return; }
		bg->cancelCurrentAction();
		bg->primaryAction(u->getPosition());
		BattleUnit* sel = game->getSavedGame()->getSavedBattle()->getSelectedUnit();
		_out += (sel && sel->getId() == id) ? "ok\n" : "err: select failed (wrong side or not visible)\n";
		return;
	}

	if (line.compare(0, 4, "act ") == 0)
	{
		char mode[16] = {0};
		char hand[8] = {0};
		std::sscanf(line.c_str(), "act %15s %7s", mode, hand);
		BattleActionType t = BA_NONE;
		if (!std::strcmp(mode, "snap")) t = BA_SNAPSHOT;
		else if (!std::strcmp(mode, "aim")) t = BA_AIMEDSHOT;
		else if (!std::strcmp(mode, "auto")) t = BA_AUTOSHOT;
		else if (!std::strcmp(mode, "throw")) t = BA_THROW;
		else if (!std::strcmp(mode, "melee")) t = BA_HIT;
		else if (!std::strcmp(mode, "launch")) t = BA_LAUNCH;
		else if (!std::strcmp(mode, "strike")) t = BA_CALL_STRIKE;
		else if (!std::strcmp(mode, "spot")) t = BA_SPOT;
		else if (!std::strcmp(mode, "jam")) t = BA_PSIJAMMER;
		else { _out += "err: modes: snap aim auto throw melee launch strike spot jam [left|right]\n"; return; }
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		BattleUnit* u = game->getSavedGame()->getSavedBattle()->getSelectedUnit();
		if (!u) { _out += "err: no selected unit (use sel first)\n"; return; }
		BattleItem* w = (hand[0] == 'l') ? u->getLeftHandWeapon() : u->getRightHandWeapon();
		if (!w) { _out += "err: empty hand\n"; return; }
		// A3: BA_CALL_STRIKE only valid with BT_CALLSTRIKE items, and vice versa.
		if ((t == BA_CALL_STRIKE) != (w->getRules()->getBattleType() == BT_CALLSTRIKE))
		{
			_out += "err: strike mode requires a call-strike item in hand\n";
			return;
		}
		// F9: BA_SPOT only valid with BT_SPOT items, and vice versa.
		if ((t == BA_SPOT) != (w->getRules()->getBattleType() == BT_SPOT))
		{
			_out += "err: spot mode requires a spot item in hand\n";
			return;
		}
		// A8: BA_PSIJAMMER only valid with BT_PSIJAMMER items, and vice versa.
		if ((t == BA_PSIJAMMER) != (w->getRules()->getBattleType() == BT_PSIJAMMER))
		{
			_out += "err: jam mode requires a psi-jammer item in hand\n";
			return;
		}
		BattleAction* ca = bg->getCurrentAction();
		ca->type = t;
		ca->actor = u;
		ca->weapon = w;
		ca->skillRules = nullptr;
		ca->waypoints.clear();
		ca->target = Position(-1, -1, -1);
		ca->targeting = true;
		ca->updateTU();
		std::string tuErr;
		bool canTu = ca->haveTU(&tuErr);
		_out += "ok tu_cost=" + std::to_string(ca->Time)
			+ " unit_tu=" + std::to_string(u->getTimeUnits())
			+ (canTu ? "\n" : (" warn: " + tuErr + "\n"));
		return;
	}

	if (line.compare(0, 3, "at ") == 0)
	{
		int x = 0, y = 0, z = 0;
		if (std::sscanf(line.c_str(), "at %d %d %d", &x, &y, &z) != 3)
		{
			_out += "err: usage at <x> <y> <z>\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		bg->primaryAction(Position(x, y, z));
		_out += "ok\n";
		return;
	}

	if (line.compare(0, 5, "drop ") == 0)
	{
		// test helper: drop a hand item onto the unit's own tile (engine dropItem).
		int unitId = 0;
		char handBuf[16] = {0};
		if (std::sscanf(line.c_str(), "drop %d %15s", &unitId, handBuf) != 2)
		{
			_out += "err: usage drop <unitId> <left|right>\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		BattleUnit* u = findBattleUnit(save, unitId);
		if (!u) { _out += "err: no such unit\n"; return; }
		BattleItem* w = (std::strcmp(handBuf, "right") == 0) ? u->getRightHandWeapon() : u->getLeftHandWeapon();
		if (!w) { _out += "err: hand empty\n"; return; }
		bg->dropItem(u->getPosition(), w);
		_out += "ok dropped " + w->getRules()->getType() + "\n";
		return;
	}

	if (line.compare(0, 5, "give ") == 0)
	{
		// A3 test helper: create an item from the mod rules and put it on a battle unit.
		int unitId = 0;
		char itemBuf[64] = {0};
		if (std::sscanf(line.c_str(), "give %d %63s", &unitId, itemBuf) != 2)
		{
			_out += "err: usage give <unitId> <itemName>\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }
		BattleUnit* u = 0;
		for (BattleUnit* bu : *save->getUnits())
		{
			if (bu->getId() == unitId) { u = bu; break; }
		}
		if (!u) { _out += "err: no unit with id " + std::to_string(unitId) + "\n"; return; }
		RuleItem* rule = game->getMod()->getItem(std::string(itemBuf), false);
		if (!rule) { _out += "err: no such item: " + std::string(itemBuf) + "\n"; return; }
		BattleItem* item = new BattleItem(rule, save->getCurrentItemId());
		// Prefer an empty hand (so `act`/menus can use it right away), then vanilla
		// pack placement (allowAutoLoadout=true: soldiers only get pack slots with it).
		bool placed = false;
		for (const auto& kv : *game->getMod()->getInventories())
		{
			if (!kv.second->isRightHand() && !kv.second->isLeftHand())
				continue;
			if (u->fitItemToInventory(kv.second, item)) { placed = true; break; }
		}
		if (!placed)
			placed = u->addItem(item, game->getMod(), false, true);
		if (!placed)
		{
			delete item;
			_out += "err: no room for item on unit " + std::to_string(unitId) + "\n";
			return;
		}
		// Unit inventories store item IDs only; an item missing from the save's
		// item pool is never serialized and silently vanishes on save/load.
		save->getItems()->push_back(item);
		_out += "ok unit=" + std::to_string(unitId) + " item=" + rule->getType()
			+ " slot=" + (item->getSlot() ? item->getSlot()->getId() : std::string("?")) + "\n";
		return;
	}

	if (line.compare(0, 5, "take ") == 0)
	{
		// A3 test helper: move an item from a ground tile into a unit's inventory
		// (no adjacency/TU check — pure state manipulation for scripted tests).
		int unitId = 0, x = 0, y = 0, z = 0;
		char itemBuf[64] = {0};
		int n = std::sscanf(line.c_str(), "take %d %d %d %d %63s", &unitId, &x, &y, &z, itemBuf);
		if (n < 4)
		{
			_out += "err: usage take <unitId> <x> <y> <z> [itemName]\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }
		BattleUnit* u = 0;
		for (BattleUnit* bu : *save->getUnits())
		{
			if (bu->getId() == unitId) { u = bu; break; }
		}
		if (!u) { _out += "err: no unit with id " + std::to_string(unitId) + "\n"; return; }
		Tile* t = save->getTile(Position(x, y, z));
		if (!t || !t->getInventory()) { _out += "err: no tile\n"; return; }
		BattleItem* item = 0;
		const bool byName = (n == 5);
		for (BattleItem* it : *t->getInventory())
		{
			if (!byName || it->getRules()->getType() == std::string(itemBuf)) { item = it; break; }
		}
		if (!item) { _out += "err: no matching item on tile\n"; return; }
		t->removeItem(item);
		bool placed = false;
		for (const auto& kv : *game->getMod()->getInventories())
		{
			if (!kv.second->isRightHand() && !kv.second->isLeftHand())
				continue;
			if (u->fitItemToInventory(kv.second, item)) { placed = true; break; }
		}
		if (!placed)
			placed = u->addItem(item, game->getMod(), false, true);
		if (!placed)
		{
			t->addItem(item, game->getMod()->getInventory("STR_GROUND"));
			_out += "err: no room on unit " + std::to_string(unitId) + "\n";
			return;
		}
		item->setTile(0);
		_out += "ok took " + item->getRules()->getType()
			+ " slot=" + (item->getSlot() ? item->getSlot()->getId() : std::string("?")) + "\n";
		return;
	}

	if (line.compare(0, 5, "stun ") == 0)
	{
		// A3 test helper: apply DT_STUN damage through the real BattleUnit::damage()
		// pipeline; if the stun threshold is crossed, finish the knockout exactly
		// like UnitDieBState does (instaFalling -> STATUS_UNCONSCIOUS).
		int unitId = 0, power = 100;
		int n = std::sscanf(line.c_str(), "stun %d %d", &unitId, &power);
		if (n < 1)
		{
			_out += "err: usage stun <unitId> [power]\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }
		BattleUnit* u = 0;
		for (BattleUnit* bu : *save->getUnits())
		{
			if (bu->getId() == unitId) { u = bu; break; }
		}
		if (!u) { _out += "err: no unit with id " + std::to_string(unitId) + "\n"; return; }
		if (u->isOut())
		{
			_out += "ok already out (status=" + std::to_string((int)u->getStatus()) + ")\n";
			return;
		}
		BattleActionAttack attack;
		attack.type = BA_NONE;
		u->damage(Position(0, 0, 1), power, game->getMod()->getDamageType(DT_STUN), save, attack);
		if (u->getHealth() > 0 && u->getStunlevel() >= u->getHealth() && u->getStatus() != STATUS_UNCONSCIOUS)
		{
			// replicate UnitDieBState::convertUnitToCorpse() knockout path:
			// drop inventory, unlink tile, spawn unconscious-body items linked to the unit.
			Position lastPos = u->getPosition();
			u->setDirection(3);
			u->instaFalling();
			if (u->getTile())
			{
				bg->getTileEngine()->itemDropInventory(u->getTile(), u);
			}
			u->setTile(nullptr, save);
			int size = u->getArmor()->getSize();
			int i = size * size - 1;
			for (int y = size - 1; y >= 0; --y)
			{
				for (int x = size - 1; x >= 0; --x)
				{
					BattleItem* body = save->createItemForTile(u->getArmor()->getCorpseBattlescape()[i], nullptr, u);
					bg->dropItem(lastPos + Position(x, y, 0), body, false);
					--i;
				}
			}
			bg->getTileEngine()->recalculateFOV();
		}
		_out += "ok stun=" + std::to_string(u->getStunlevel())
			+ " hp=" + std::to_string(u->getHealth())
			+ " status=" + std::to_string((int)u->getStatus()) + "\n";
		return;
	}

	if (line == "fixslots")
	{
		// Repair legacy/corrupt saves: items whose inventory slot pointer is null
		// (e.g. created by an older 'give' build) would segfault Inventory::drawItems.
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!save) { _out += "err: no battle\n"; return; }
		int fixed = 0, lost = 0;
		for (BattleUnit* bu : *save->getUnits())
		{
			for (BattleItem* bi : *bu->getInventory())
			{
				if (bi->getSlot())
					continue;
				bool placed = false;
				for (const auto& s : game->getMod()->getInvsList())
				{
					RuleInventory* slot = game->getMod()->getInventory(s);
					if (!slot || slot->getType() == INV_GROUND)
						continue;
					if (bu->fitItemToInventory(slot, bi)) { placed = true; break; }
				}
				if (placed) ++fixed;
				else ++lost;
			}
		}
		_out += "ok fixed=" + std::to_string(fixed) + " unplaceable=" + std::to_string(lost) + "\n";
		return;
	}

	if (line == "nodes")
	{
		// T28c: spawn-node rank histogram (rank:priority counts) for the current map.
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }
		std::map<int, std::map<int, int>> hist;
		for (Node* n : *save->getNodes())
			if (!n->isDummy()) hist[n->getRank()][n->getPriority()]++;
		for (auto& r : hist)
			for (auto& p : r.second)
			{
				char buf[96];
				std::snprintf(buf, sizeof(buf), "{\"e\":\"node\",\"rank\":%d,\"prio\":%d,\"count\":%d}\n",
					r.first, p.first, p.second);
				_out += buf;
			}
		return;
	}

	if (line.compare(0, 3, "tp ") == 0)
	{
		// TEST-ONLY bridge helper (extraction-chain verification): hard-move a
		// unit to x,y,z if the tile is free and has floor. Not a game feature.
		int id = 0, x = 0, y = 0, z = 0;
		if (std::sscanf(line.c_str(), "tp %d %d %d %d", &id, &x, &y, &z) != 4)
		{
			_out += "err: usage tp <id> <x> <y> <z>\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		// NOTE: BattleUnit::getId() is the GEOSCAPE soldier id, not the vector
		// index — find the unit by id, do not index the vector.
		BattleUnit* u = 0;
		if (save)
			for (size_t i = 0; i < save->getUnits()->size() && !u; ++i)
				if ((*save->getUnits())[i]->getId() == id) u = (*save->getUnits())[i];
		if (!u) { _out += "err: no unit\n"; return; }
		Tile* from = save->getTile(u->getPosition());
		Tile* to = save->getTile(Position(x, y, z));
		if (!to || !to->getMapData(O_FLOOR) || to->getUnit())
		{
			_out += "err: dest blocked/no floor\n";
			return;
		}
		if (from) from->setUnit(0);
		to->setUnit(u);
		u->setTile(to, save); // also updates _tile — isInExitArea reads _tile!
		u->setPosition(Position(x, y, z), false);
		_out += "ok\n";
		return;
	}

	if (line.compare(0, 5, "kill ") == 0)
	{
		// TEST-ONLY bridge helper (extraction-chain verification): drop a unit's
		// HP to 0; it dies on its next think tick like any combat kill. Not a game feature.
		int id = 0;
		if (std::sscanf(line.c_str(), "kill %d", &id) != 1)
		{
			_out += "err: usage kill <id>\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		BattleUnit* u = 0;
		if (save)
			for (size_t i = 0; i < save->getUnits()->size() && !u; ++i)
				if ((*save->getUnits())[i]->getId() == id) u = (*save->getUnits())[i];
		if (!u) { _out += "err: no unit\n"; return; }
		BattleActionAttack atk{};
		u->damage(Position(0, 0, 0), 100, game->getMod()->getDamageType(DT_HE), save, atk);
		_out += "ok\n";
		return;
	}

	if (line == "abort")
	{
		// T28d: open the AbortMissionState ("Leave map") dialog natively,
		// exactly as the sidebar exit button does.
		BattlescapeState* bs = topBattle(game);
		if (!bs) { _out += "not in battlescape\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }
		game->pushState(new AbortMissionState(save, bs));
		_out += "ok\n";
		return;
	}

	if (line == "exits")
	{
		// T28d: extraction-zone dump — every floor tile whose special type is
		// END_POINT (STT_END_POINT), i.e. tiles that count for isInExitArea.
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }
		int count = 0;
		char buf[96];
		for (int z = 0; z < save->getMapSizeZ(); ++z)
			for (int y = 0; y < save->getMapSizeY(); ++y)
				for (int x = 0; x < save->getMapSizeX(); ++x)
				{
					Tile* t = save->getTile(Position(x, y, z));
					if (t && t->getFloorSpecialTileType() == END_POINT)
					{
						std::snprintf(buf, sizeof(buf), "{\"e\":\"exit\",\"x\":%d,\"y\":%d,\"z\":%d}\n", x, y, z);
						_out += buf;
						++count;
					}
				}
		std::snprintf(buf, sizeof(buf), "{\"e\":\"exit_total\",\"count\":%d}\n", count);
		_out += buf;
		return;
	}

	if (line == "vis")
	{
		// T27/F3 verification dump: night shade + per-unit view/camo/kneel values.
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }
		Mod* mod = game->getMod();
		char buf[512];
		std::snprintf(buf, sizeof(buf), "{\"e\":\"vis\",\"shade\":%d,\"darkThr\":%d,\"kneelGlob\":%d}",
			save->getGlobalShade(), mod->getMaxDarknessToSeeUnits(), mod->getKneelBonusGlobal());
		_out += buf; _out += "\n";
		// T28c: craft identity dump. NOTE: isInBattlescape is set by
		// setCraft() for ANY mission, NOT proof of landing — deployment proof
		// is the spawn pattern (scattered node spawns = !_craftDeployed,
		// see addXCOMUnit fallback which is unreachable when deployed).
		if (!game->getSavedGame()->getBases()->empty() &&
			!game->getSavedGame()->getBases()->front()->getCrafts()->empty())
		{
			Craft* mc = game->getSavedGame()->getBases()->front()->getCrafts()->front();
			std::snprintf(buf, sizeof(buf), "{\"e\":\"craft\",\"type\":\"%s\",\"status\":\"%s\"}",
				mc->getType().c_str(), mc->getStatus().c_str());
			_out += buf; _out += "\n";
		}
		std::vector<BattleUnit*> players, hostiles;
		for (BattleUnit* bu : *save->getUnits())
		{
			if (bu->getFaction() == FACTION_PLAYER) players.push_back(bu);
			else if (bu->getFaction() == FACTION_HOSTILE) hostiles.push_back(bu);
		}
		for (BattleUnit* bu : players)
		{
			const Armor* ar = bu->getArmor();
			BattleItem* w = bu->getRightHandWeapon();
			if (!w) w = bu->getLeftHandWeapon();
			int kb = w ? w->getRules()->getKneelBonus(mod) : -1;
			int acc = (w && w->getRules()->getBattleType() == BT_FIREARM) ? w->getRules()->getAccuracySnap() : -1;
			std::snprintf(buf, sizeof(buf),
				"{\"e\":\"visu\",\"id\":%d,\"armor\":\"%s\",\"viewDark\":%d,\"viewDay\":%d,"
				"\"camoDay\":%d,\"camoDark\":%d,\"sneak\":%d,\"kneel\":%d,\"kneelBonus\":%d,\"accSnap\":%d,"
				"\"psiDef\":%d,\"fearImm\":%d}",
				bu->getId(), ar->getType().c_str(),
				bu->getMaxViewDistanceAtDark(0), bu->getMaxViewDistanceAtDay(0),
				ar->getCamouflageAtDay(), ar->getCamouflageAtDark(),
				ar->allowsSneaking(bu->isSmallUnit()) ? 1 : 0,
				bu->isKneeled() ? 1 : 0, kb, acc,
				ar->getPsiDefence(bu), ar->getFearImmune() ? 1 : 0);
			_out += buf; _out += "\n";
		}
		for (BattleUnit* bu : hostiles)
		{
			std::snprintf(buf, sizeof(buf), "{\"e\":\"visu\",\"id\":%d,\"hostile\":1,\"armor\":\"%s\",\"viewDark\":%d",
				bu->getId(), bu->getArmor()->getType().c_str(), bu->getMaxViewDistanceAtDark(0));
			_out += buf;
			_out += ",\"vsPlayer\":[";
			for (size_t i = 0; i < players.size(); ++i)
			{
				if (i) _out += ",";
				_out += std::to_string(players[i]->getId()) + ":" + std::to_string(bu->getMaxViewDistanceAtDark(players[i]));
			}
			_out += "]}\n";
			// T28: psi attack strength of this hostile (psi amp item) for the
			// psiAttackCalculate arithmetic proof (attackStrength vs 30+psiDef).
			if (BattleItem* pa = bu->getUtilityWeapon(BT_PSIAMP))
			{
				std::snprintf(buf, sizeof(buf),
					"{\"e\":\"psiw\",\"id\":%d,\"panic\":%d,\"mind\":%d}",
					bu->getId(), pa->getRules()->getAccuracyPanic(), pa->getRules()->getAccuracyMind());
				_out += buf; _out += "\n";
			}
		}
		return;
	}

	if (line.compare(0, 9, "setarmor ") == 0)
	{
		// T27 test helper: geoscape soldier armor swap (battle armor is fixed at
		// battle start, so this must run BEFORE newbattle). -1 = all soldiers.
		int soldierId = 0;
		char armorBuf[64] = {0};
		if (std::sscanf(line.c_str(), "setarmor %d %63s", &soldierId, armorBuf) != 2)
		{ _out += "err: usage setarmor <soldierId|-1> <armorRuleName>\n"; return; }
		Armor* ar = game->getMod()->getArmor(std::string(armorBuf), false);
		if (!ar) { _out += "err: no such armor: " + std::string(armorBuf) + "\n"; return; }
		int n = 0;
		for (Base* base : *game->getSavedGame()->getBases())
		{
			for (Soldier* s : *base->getSoldiers())
			{
				if (soldierId == -1 || s->getId() == soldierId)
				{
					s->setArmor(ar, false);
					++n;
				}
			}
		}
		if (!n) { _out += "err: no matching soldier\n"; return; }
		_out += "ok soldiers=" + std::to_string(n) + " armor=" + ar->getType() + "\n";
		return;
	}

	if (line.compare(0, 7, "explode") == 0)
	{
		// A1 fire-support primitive: trigger an explosion at a tile (default HE grenade).
		int x = 0, y = 0, z = 0;
		char itemBuf[64] = {0};
		int got = std::sscanf(line.c_str(), "explode %d %d %d %63s", &x, &y, &z, itemBuf);
		if (got < 3) { _out += "err: usage explode <x> <y> <z> [itemId]\n"; return; }
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }
		std::string itemId = (got >= 4 && itemBuf[0]) ? std::string(itemBuf) : std::string("STR_HIGH_EXPLOSIVE");
		RuleItem* rule = game->getMod()->getItem(itemId, false);
		if (!rule) { _out += "err: no such item: " + itemId + "\n"; return; }
		// Synthetic explosive item; kept alive for the explosion animation's lifetime
		// (test tool; bounded by number of explode commands per session).
		static std::vector<BattleItem*> _syntheticShells;
		BattleItem* shell = new BattleItem(rule, save->getCurrentItemId());
		_syntheticShells.push_back(shell);
		// ExplosionBState center is in VOXEL space (explode() does center.toTile()); convert tile->voxel.
		Position tilePos(x, y, z);
		Position center = tilePos.toVoxel();
		BattleActionAttack attack{ BA_NONE, nullptr, shell, shell };
		bg->statePushNext(new ExplosionBState(bg, LastPositions(center), attack, save->getTile(tilePos)));
		_out += "ok (explosion at " + std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(z)
			+ " item=" + itemId + ")\n";
		return;
	}

	if (line.compare(0, 7, "support") == 0)
	{
		// A2 Fire Support: queue a support strike (artillery or airstrike).
		// Usage: support artillery|airstrike <x> <y> <z> [weaponItem]
		char kindBuf[16] = {0};
		char weaponBuf[64] = {0};
		int x = 0, y = 0, z = 0;
		int got = std::sscanf(line.c_str(), "support %15s %d %d %d %63s", kindBuf, &x, &y, &z, weaponBuf);
		if (got < 4) { _out += "err: usage support artillery|airstrike <x> <y> <z> [weaponItem]\n"; return; }
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		if (!save) { _out += "err: no battle\n"; return; }

		SupportStrike::Kind kind;
		if (std::strcmp(kindBuf, "artillery") == 0)
			kind = SupportStrike::ARTILLERY;
		else if (std::strcmp(kindBuf, "airstrike") == 0)
			kind = SupportStrike::AIRSTRIKE;
		else
		{ _out += "err: kind must be artillery or airstrike\n"; return; }

		// Artillery: 3 shots over 3 turns (turnsRemaining starts at 3; ticks 2/1/0 = shots, -1 = removal).
		// Airstrike: 1 turn (turnsRemaining starts at 1; ticks to 0 = direct hit, -1 = removal).
		int initialTurns = (kind == SupportStrike::ARTILLERY) ? 3 : 1;

		SupportStrike strike;
		strike.kind = kind;
		strike.target = Position(x, y, z);
		strike.turnsRemaining = initialTurns;
		if (got >= 5 && weaponBuf[0])
		{
			if (!game->getMod()->getItem(weaponBuf, false))
			{ _out += std::string("err: unknown weapon item ") + weaponBuf + "\n"; return; }
			strike.weapon = weaponBuf;
		}
		save->addSupportStrike(strike);

		// A11: counter-battery — the operator is the currently selected player unit.
		if (kind == SupportStrike::ARTILLERY)
			save->maybeQueueCounterBattery(save->getSelectedUnit());

		// JSON response: {e:"strike_queued", kind, target, eta} — eta = turns until strike fully resolved.
		_out += "{\"e\":\"strike_queued\",\"kind\":\"" + std::string(kindBuf) + "\",\"target\":{\"x\":" + std::to_string(x)
			+ ",\"y\":" + std::to_string(y) + ",\"z\":" + std::to_string(z) + "},\"eta\":" + std::to_string(initialTurns) + "}\n";
		return;
	}

	if (line == "budget")
	{
		// A5: per-mission fire-support budget (air/artillery rights; -1 = unlimited).
		SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!save) { _out += "not in battlescape\n"; return; }
		_out += "{\"airRemaining\":" + std::to_string(save->getSupportAirRemaining())
			+ ",\"artilleryRemaining\":" + std::to_string(save->getSupportArtilleryRemaining())
			+ ",\"country\":\"" + save->getSupportCountry()
			+ "\",\"funding\":" + std::to_string(save->getSupportFunding())
			+ ",\"pact\":" + (save->getSupportPact() ? "true" : "false")
			+ ",\"alienSympathizer\":" + (save->getSupportAlienSympathizer() ? "true" : "false")
			+ ",\"alienRemaining\":" + std::to_string(save->getAlienSupportRemaining())
			+ ",\"counterRemaining\":" + std::to_string(save->getAlienCounterRemaining())
			+ ",\"commandRemaining\":" + std::to_string(save->getCommandRemaining())
			+ ",\"strikesQueued\":" + std::to_string((int)save->getSupportStrikes().size()) + "}\n";
		return;
	}

	if (line.rfind("ambush", 0) == 0)
	{
		// A19 kademe4: deterministic ambush-state dump for an attacker/victim pair
		// (no RNG shots; mirrors the TileEngine::hitUnit gate).
		SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!save) { _out += "not in battlescape\n"; return; }
		int atkId = -1, vicId = -1;
		if (sscanf(line.c_str(), "ambush %d %d", &atkId, &vicId) != 2) { _out += "usage: ambush <atkId> <vicId>\n"; return; }
		BattleUnit* atk = nullptr;
		BattleUnit* vic = nullptr;
		for (BattleUnit* bu : *save->getUnits())
		{
			if (bu->getId() == atkId) atk = bu;
			if (bu->getId() == vicId) vic = bu;
		}
		if (!atk) { _out += "err: no unit " + std::to_string(atkId) + "\n"; return; }
		if (!vic) { _out += "err: no unit " + std::to_string(vicId) + "\n"; return; }
		int multWeapon = 0, multAmmo = 0;
		for (BattleItem* bi : *atk->getInventory())
		{
			if (!bi || !bi->getRules() || !bi->getSlot()) continue;
			if (!bi->getSlot()->isRightHand() && !bi->getSlot()->isLeftHand()) continue;
			const int m = bi->getRules()->getAmbushMultiplier();
			const BattleType bt = bi->getRules()->getBattleType();
			if ((bt == BT_FIREARM || bt == BT_MELEE) && m > multWeapon) multWeapon = m;
			else if (bt == BT_AMMO && m > multAmmo) multAmmo = m;
		}
		const int tss = atk->getTurnsSinceSpottedByFaction(vic->getFaction());
		const int mult = multWeapon > multAmmo ? multWeapon : multAmmo;
		const bool applies = tss > 0 && mult > 0 && atk->getFaction() != vic->getFaction();
		_out += "{\"atk\":" + std::to_string(atkId)
			+ ",\"vic\":" + std::to_string(vicId)
			+ ",\"tss\":" + std::to_string(tss)
			+ ",\"multWeapon\":" + std::to_string(multWeapon)
			+ ",\"multAmmo\":" + std::to_string(multAmmo)
			+ ",\"applies\":" + (applies ? "1" : "0") + "}\n";
		return;
	}

	if (line.rfind("sniperdbg", 0) == 0)
	{
		// TEMP A18 debug: replicate the spotter scan with per-step output.
		SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!save) { _out += "not in battlescape\n"; return; }
		BattleUnit* u = save->getSelectedUnit();
		if (!u) { _out += "no selected unit\n"; return; }
		int x = 0, y = 0, z = 0;
		if (sscanf(line.c_str(), "sniperdbg %d %d %d", &x, &y, &z) != 3) { _out += "usage: sniperdbg <x> <y> <z>\n"; return; }
		Position target(x, y, z);
		Tile* targetTile = save->getTile(target);
		_out += std::string("targetTile=") + (targetTile ? "ok" : "NULL")
			+ " targetUnit=" + (targetTile && targetTile->getUnit() ? std::to_string(targetTile->getUnit()->getId()) : "none") + "\n";
		const Position up = u->getPosition();
		_out += "attacker pos=" + std::to_string(up.x) + "," + std::to_string(up.y) + "," + std::to_string(up.z)
			+ " faction=" + std::to_string(u->getFaction()) + "\n";
		TileEngine te(save, const_cast<Mod*>(game->getMod()));
		for (int dx = -1; dx <= 1; ++dx)
			for (int dy = -1; dy <= 1; ++dy)
			{
				if (dx == 0 && dy == 0) continue;
				Tile* t = save->getTile(Position(up.x + dx, up.y + dy, up.z));
				if (!t) { continue; }
				BattleUnit* spotter = t->getUnit();
				if (!spotter || spotter == u) continue;
				BattleItem* rh = spotter->getRightHandWeapon();
				BattleItem* lh = spotter->getLeftHandWeapon();
				_out += "adj " + std::to_string(up.x + dx) + "," + std::to_string(up.y + dy) + "," + std::to_string(up.z)
					+ " unit=" + std::to_string(spotter->getId())
					+ " faction=" + std::to_string(spotter->getFaction())
					+ " isOut=" + (spotter->isOut() ? "1" : "0")
					+ " rh=" + (rh ? rh->getRules()->getType() : "-")
					+ " lh=" + (lh ? lh->getRules()->getType() : "-")
					+ " rhSpot=" + (rh && rh->getRules()->isSpotterItem() ? "1" : "0")
					+ " lhSpot=" + (lh && lh->getRules()->isSpotterItem() ? "1" : "0")
					+ " visible=" + (te.visible(spotter, targetTile) ? "1" : "0") + "\n";
			}
		return;
	}

	if (line.rfind("sniper", 0) == 0)
	{
		// A18 test hook: firing accuracy of the selected unit's held weapon at the
		// given target, with and without the spotter bonus applied (deterministic).
		SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!save) { _out += "not in battlescape\n"; return; }
		BattleUnit* u = save->getSelectedUnit();
		if (!u) { _out += "no selected unit\n"; return; }
		int x = 0, y = 0, z = 0;
		char handBuf[8] = {0};
		int nargs = sscanf(line.c_str(), "sniper %d %d %d %7s", &x, &y, &z, handBuf);
		if (nargs != 3 && nargs != 4) { _out += "usage: sniper <x> <y> <z> [left|right]\n"; return; }
		BattleItem* weapon = 0;
		if (nargs == 4 && !std::strcmp(handBuf, "left"))
			weapon = u->getLeftHandWeapon();
		else if (nargs == 4 && !std::strcmp(handBuf, "right"))
			weapon = u->getRightHandWeapon();
		else
		{
			weapon = u->getRightHandWeapon();
			if (!weapon || !weapon->getRules() || weapon->getRules()->getBattleType() != BT_FIREARM)
				weapon = u->getLeftHandWeapon();
		}
		if (!weapon || !weapon->getRules()) { _out += "no weapon in hand\n"; return; }
		Position target(x, y, z);
		int aimedWith = BattleUnit::getFiringAccuracy(BattleActionAttack::GetBeforeShoot(BA_AIMEDSHOT, u, weapon), game->getMod(), target, save);
		int aimedBase = BattleUnit::getFiringAccuracy(BattleActionAttack::GetBeforeShoot(BA_AIMEDSHOT, u, weapon), game->getMod());
		int snapWith = BattleUnit::getFiringAccuracy(BattleActionAttack::GetBeforeShoot(BA_SNAPSHOT, u, weapon), game->getMod(), target, save);
		int snapBase = BattleUnit::getFiringAccuracy(BattleActionAttack::GetBeforeShoot(BA_SNAPSHOT, u, weapon), game->getMod());
		int autoWith = BattleUnit::getFiringAccuracy(BattleActionAttack::GetBeforeShoot(BA_AUTOSHOT, u, weapon), game->getMod(), target, save);
		int autoBase = BattleUnit::getFiringAccuracy(BattleActionAttack::GetBeforeShoot(BA_AUTOSHOT, u, weapon), game->getMod());
		_out += std::string("{\"battleType\":") + std::to_string(weapon->getRules()->getBattleType())
			+ ",\"sniperWeapon\":" + (weapon->getRules()->isSniperWeapon() ? "1" : "0")
			+ ",\"spotterActive\":" + (aimedWith > aimedBase ? "1" : "0")
			+ ",\"aimedBase\":" + std::to_string(aimedBase) + ",\"aimedWith\":" + std::to_string(aimedWith)
			+ ",\"snapBase\":" + std::to_string(snapBase) + ",\"snapWith\":" + std::to_string(snapWith)
			+ ",\"autoBase\":" + std::to_string(autoBase) + ",\"autoWith\":" + std::to_string(autoWith) + "}\n";
		return;
	}

	if (line.compare(0, 7, "command") == 0)
	{
		// A9/A10: radio command. "command" / "command status" -> quota + leader id.
		// "command cover" / "command assault" -> issue the command via the leader.
		// Optional trailing unitId forces the actor (tests the leader gate).
		SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!save) { _out += "not in battlescape\n"; return; }
		char sub[16] = {0};
		int forceId = -1;
		std::sscanf(line.c_str(), "command %15s %d", sub, &forceId);
		BattleUnit* leader = save->getCommandLeader();
		if (sub[0] == 0 || !std::strcmp(sub, "status"))
		{
			_out += "{\"commandRemaining\":" + std::to_string(save->getCommandRemaining())
				+ ",\"leaderId\":" + std::to_string(leader ? leader->getId() : -1) + "}\n";
			return;
		}
		BattleActionType t = BA_NONE;
		if (!std::strcmp(sub, "cover")) t = BA_COMMAND_COVER;
		else if (!std::strcmp(sub, "assault")) t = BA_COMMAND_ASSAULT;
		else { _out += "err: subcommands: status cover assault\n"; return; }
		if (!leader && forceId < 0) { _out += "err: no living player unit with a command radio\n"; return; }
		BattleUnit* actor = leader;
		if (forceId >= 0)
		{
			actor = 0;
			for (BattleUnit* bu : *save->getUnits())
			{
				if (bu->getId() == forceId) { actor = bu; break; }
			}
			if (!actor) { _out += "err: no such unit id\n"; return; }
		}
		BattleItem* radio = 0;
		for (BattleItem* item : *actor->getInventory())
		{
			if (item->getRules()->getCommandAction().commandsPerBattle > 0) { radio = item; break; }
		}
		if (!radio) { _out += "err: actor carries no command radio\n"; return; }
		BattleAction ca;
		ca.type = t;
		ca.actor = actor;
		ca.weapon = radio;
		ca.updateTU();
		std::string msg;
		bool ok = save->issueCommand(&ca, msg);
		_out += "{\"ok\":" + (ok ? std::string("true") : std::string("false"))
			+ ",\"msg\":\"" + msg
			+ "\",\"commandRemaining\":" + std::to_string(save->getCommandRemaining()) + "}\n";
		return;
	}

	if (line.compare(0, 7, "strikes") == 0)
	{
		// A2 Fire Support: dump the pending support strike queue.
		SavedBattleGame* save = game->getSavedGame() ? game->getSavedGame()->getSavedBattle() : nullptr;
		if (!save) { _out += "not in battlescape\n"; return; }
		_out += "[";
		bool first = true;
		for (const SupportStrike& s : save->getSupportStrikes())
		{
			if (!first) _out += ",";
			first = false;
			_out += "{\"kind\":\"" + std::string(s.kind == SupportStrike::ARTILLERY ? "artillery" : "airstrike")
				+ "\",\"x\":" + std::to_string(s.target.x) + ",\"y\":" + std::to_string(s.target.y)
				+ ",\"z\":" + std::to_string(s.target.z) + ",\"turnsRemaining\":" + std::to_string(s.turnsRemaining)
				+ ",\"weapon\":\"" + s.weapon + "\""
				+ ",\"hostile\":" + std::to_string(s.hostile ? 1 : 0) + "}";
		}
		_out += "]\n";
		return;
	}

	if (line.compare(0, 5, "move ") == 0)
	{
		int id = 0, x = 0, y = 0, z = 0;
		if (std::sscanf(line.c_str(), "move %d %d %d %d", &id, &x, &y, &z) != 4)
		{
			_out += "err: usage move <unitId> <x> <y> <z>\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		BattleUnit* u = findBattleUnit(save, id);
		if (!u) { _out += "err: no such unit\n"; return; }
		bg->cancelCurrentAction();
		bg->primaryAction(u->getPosition());      // select
		BattleUnit* sel = save->getSelectedUnit();
		if (!sel || sel->getId() != id) { _out += "err: select failed (not player turn?)\n"; return; }
		Position dest(x, y, z);
		bg->primaryAction(dest);                   // path preview
		if (dest != u->getPosition() && save->getPathfinding()->getStartDirection() == -1)
		{
			bg->cancelCurrentAction();
			_out += "err: no path to target\n";
			return;
		}
		if (Options::battleNewPreviewPath != PATH_NONE)
			bg->primaryAction(dest);               // confirm -> UnitWalkBState
		if (dest == u->getPosition())
		{
			_out += "ok (already there)\n";
			return;
		}
		// B3: the walk runs async; verify afterwards in checkPendingMove()
		// and emit a move_failed event if the engine silently aborted.
		_pendingMove.active = true;
		_pendingMove.unitId = id;
		_pendingMove.fx = u->getPosition().x;
		_pendingMove.fy = u->getPosition().y;
		_pendingMove.fz = u->getPosition().z;
		_pendingMove.tx = x;
		_pendingMove.ty = y;
		_pendingMove.tz = z;
		_pendingMove.deadlineMs = SDL_GetTicks() + 30000;
		_out += "ok (walking)\n";
		return;
	}

	if (line.compare(0, 6, "shoot ") == 0)
	{
		int id = 0, tid = 0;
		char mode[16] = {0};
		int cnt = std::sscanf(line.c_str(), "shoot %d %d %15s", &id, &tid, mode);
		if (cnt < 2)
		{
			_out += "err: usage shoot <unitId> <targetId> [snap|aim|auto]\n";
			return;
		}
		if (cnt < 3 || !mode[0])
			std::strcpy(mode, "snap");
		BattleActionType t = BA_SNAPSHOT;
		if (!std::strcmp(mode, "aim")) t = BA_AIMEDSHOT;
		else if (!std::strcmp(mode, "auto")) t = BA_AUTOSHOT;
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		BattleUnit* u = findBattleUnit(save, id);
		BattleUnit* tgt = findBattleUnit(save, tid);
		if (!u || !tgt) { _out += "err: no such unit\n"; return; }
		bg->cancelCurrentAction();
		bg->primaryAction(u->getPosition()); // select
		BattleUnit* sel = save->getSelectedUnit();
		if (!sel || sel->getId() != id) { _out += "err: select failed\n"; return; }
		// Shoot from the hand holding a firearm (launcher in the left hand
		// with ammo in the right is a valid loadout; getRightHandWeapon alone
		// would miss it).
		BattleItem* w = 0;
		for (BattleItem* cand : { sel->getRightHandWeapon(), sel->getLeftHandWeapon() })
		{
			if (cand && cand->getRules()->getBattleType() == BT_FIREARM) { w = cand; break; }
		}
		if (!w) { _out += "err: no firearm in hands\n"; return; }
		BattleAction* ca = bg->getCurrentAction();
		ca->type = t;
		ca->actor = sel;
		ca->weapon = w;
		ca->skillRules = nullptr;
		ca->waypoints.clear();
		ca->targeting = true;
		ca->updateTU();
		std::string tuErr;
		if (!ca->haveTU(&tuErr))
		{
			bg->cancelCurrentAction();
			_out += "err: " + (tuErr.empty() ? std::string("no TU cost for action") : tuErr) + "\n";
			return;
		}
		// B3: validate with the engine's OWN queries before committing, so
		// invalid shots report an error instead of a silent no-op.
		Position tpos = tgt->getPosition();
		if (tgt->isOut() || tgt->isOutThresholdExceed())
		{
			bg->cancelCurrentAction();
			_out += "err: target dead/unconscious\n";
			return;
		}
		if (w->getRules()->isOutOfRange(sel->distance3dToPositionSq(tpos)))
		{
			bg->cancelCurrentAction();
			_out += "err: out of range\n";
			return;
		}
		TileEngine* te = save->getTileEngine();
		Tile* ttile = save->getTile(tpos);
		if (!ttile)
		{
			bg->cancelCurrentAction();
			_out += "err: target tile invalid\n";
			return;
		}
		// Same line-of-fire query ProjectileFlyBState::init uses; also covers
		// cross-level shots (no LOF between z-levels without stairs/ramps).
		Position originVoxel = te->getOriginVoxel(*ca, save->getTile(sel->getPosition()));
		Position scanVoxel;
		if (!te->canTargetUnit(&originVoxel, ttile, &scanVoxel, sel, false))
		{
			bg->cancelCurrentAction();
			_out += "err: no line of fire\n";
			return;
		}
		bg->primaryAction(tgt->getPosition());
		_out += "ok\n";
		return;
	}

	if (line.compare(0, 6, "throw ") == 0)
	{
		// T31: throw <unitId> <x> <y> <z> [left|right] with pre-validation.
		// Mirrors the engine's own gates (range + discrete-curvature landing
		// check) so a bad target reports an error instead of the silent
		// STR_UNABLE_TO_THROW_HERE pop inside ProjectileFlyBState::execute.
		int id = 0, x = 0, y = 0, z = 0;
		char hand[8] = {0};
		int cnt = std::sscanf(line.c_str(), "throw %d %d %d %d %7s", &id, &x, &y, &z, hand);
		if (cnt < 4)
		{
			_out += "err: usage throw <unitId> <x> <y> <z> [left|right]\n";
			return;
		}
		BattlescapeGame* bg = topBattleGame(game);
		if (!bg) { _out += "not in battlescape\n"; return; }
		if (bg->isBusy()) { _out += "err: busy\n"; return; }
		SavedBattleGame* save = game->getSavedGame()->getSavedBattle();
		BattleUnit* u = findBattleUnit(save, id);
		if (!u) { _out += "err: no such unit\n"; return; }
		bg->cancelCurrentAction();
		bg->primaryAction(u->getPosition()); // select
		BattleUnit* sel = save->getSelectedUnit();
		if (!sel || sel->getId() != id) { _out += "err: select failed\n"; return; }
		// Hand: explicit, else first hand holding a throwable item.
		BattleItem* w = 0;
		if (hand[0] == 'l') w = sel->getLeftHandWeapon();
		else if (hand[0] == 'r') w = sel->getRightHandWeapon();
		else
		{
			for (BattleItem* cand : { sel->getLeftHandWeapon(), sel->getRightHandWeapon() })
			{
				if (cand && cand->getRules()->getCostThrow().Time > 0) { w = cand; break; }
			}
			if (!w) w = sel->getLeftHandWeapon() ? sel->getLeftHandWeapon() : sel->getRightHandWeapon();
		}
		if (!w) { bg->cancelCurrentAction(); _out += "err: empty hand\n"; return; }
		if (w->getRules()->getCostThrow().Time == 0)
		{
			bg->cancelCurrentAction();
			_out += "err: item not throwable\n";
			return;
		}
		BattleAction* ca = bg->getCurrentAction();
		ca->type = BA_THROW;
		ca->actor = sel;
		ca->weapon = w;
		ca->skillRules = nullptr;
		ca->waypoints.clear();
		ca->target = Position(-1, -1, -1);
		ca->targeting = true;
		ca->updateTU();
		std::string tuErr;
		if (!ca->haveTU(&tuErr))
		{
			bg->cancelCurrentAction();
			_out += "err: " + tuErr + "\n";
			return;
		}
		Position tpos(x, y, z);
		ca->target = tpos; // validThrowRange reads action->target
		TileEngine* te = save->getTileEngine();
		Tile* ttile = save->getTile(tpos);
		if (!ttile)
		{
			bg->cancelCurrentAction();
			_out += "err: target tile invalid\n";
			return;
		}
		// Same strength/weight range gate ProjectileFlyBState::init uses.
		Position originVoxel = te->getOriginVoxel(*ca, save->getTile(sel->getPosition()));
		if (!ProjectileFlyBState::validThrowRange(ca, originVoxel, ttile, save->getDepth()))
		{
			bg->cancelCurrentAction();
			_out += "err: out of throw range (strength/weight)\n";
			return;
		}
		// Landing-tile blocking check (same condition as TileEngine::validateThrow).
		if (ttile->getMapData(O_OBJECT)
			&& ttile->getMapData(O_OBJECT)->getTUCost(MT_WALK) == Pathfinding::INVALID_MOVE_COST
			&& !(ttile->isBigWall()
				&& (ttile->getMapData(O_OBJECT)->getBigWall() < 1
					|| ttile->getMapData(O_OBJECT)->getBigWall() > 3)))
		{
			bg->cancelCurrentAction();
			_out += "err: landing tile blocked\n";
			return;
		}
		// Dry-run of validateThrow's discrete curvature search (no obstacle
		// side effects). If no arc lands exactly on the target tile, report
		// where the first non-out-of-bounds arc would land instead.
		Position targetVoxel = tpos.toVoxel() + Position(8, 8, (1 + -ttile->getTerrainLevel()));
		double curvature = std::max(0.48, 1.73 / sqrt(sqrt((double)sel->getBaseStats()->strength / (double)w->getTotalWeight())) + (sel->isKneeled() ? 0.1 : 0.0));
		std::vector<Position> traj;
		traj.resize(16 * 20);
		bool found = false;
		Position miss(-1, -1, -1);
		double c = curvature;
		while (!found && c < 5.0)
		{
			traj.clear();
			int test = te->calculateParabolaVoxel(originVoxel, targetVoxel, true, &traj, sel, c, Position(0, 0, 0));
			Position tilePos = Projectile::getPositionFromEnd(traj, Projectile::ItemDropVoxelOffset).toTile();
			if (test != V_OUTOFBOUNDS && tilePos == tpos) found = true;
			else
			{
				if (test != V_OUTOFBOUNDS && miss.x < 0) miss = tilePos;
				c += 0.5;
			}
		}
		if (!found)
		{
			bg->cancelCurrentAction();
			std::string m = "err: no arc lands on target";
			if (miss.x >= 0)
				m += " (would land at " + std::to_string(miss.x) + "," + std::to_string(miss.y) + "," + std::to_string(miss.z) + ")";
			_out += m + "\n";
			return;
		}
		// Arm the fuse exactly like SkillMenuState does for player throws
		// (BT_GRENADE: instant fuse); without this the bomb lands inert.
		if (w->getRules()->getBattleType() == BT_GRENADE)
		{
			w->setFuseTimer(0);
			w->setFuseEnabled(true);
		}
		bg->primaryAction(tpos);
		_out += "ok\n";
		return;
	}

	if (line.compare(0, 5, "saves") == 0)
	{
		std::vector<SaveInfo> saves = SavedGame::getList(game->getLanguage(), true);
		if (saves.empty()) { _out += "(no saves)\n"; return; }
		for (size_t i = 0; i < saves.size(); ++i)
		{
			_out += std::to_string(i) + " | " + saves[i].displayName + " | "
				+ saves[i].fileName + " | " + saves[i].isoDate + " " + saves[i].isoTime + "\n";
		}
		return;
	}

	if (line.compare(0, 5, "load ") == 0)
	{
		std::string want = line.substr(5);
		while (!want.empty() && (want.back() == '\r' || want.back() == '\n' || want.back() == ' '))
			want.pop_back();
		if (want.empty()) { _out += "err: usage load <name|fileName>\n"; return; }
		std::string wl = want;
		for (auto& c : wl) c = (char)std::tolower((unsigned char)c);
		std::vector<SaveInfo> saves = SavedGame::getList(game->getLanguage(), true);
		std::vector<SaveInfo> matches;
		for (const auto& s : saves)
		{
			std::string dn = s.displayName, fn = s.fileName;
			for (auto& c : dn) c = (char)std::tolower((unsigned char)c);
			for (auto& c : fn) c = (char)std::tolower((unsigned char)c);
			if (dn.find(wl) != std::string::npos || fn.find(wl) != std::string::npos)
				matches.push_back(s);
		}
		if (matches.empty()) { _out += "err: no save matches '" + want + "'\n"; return; }
		if (matches.size() > 1)
		{
			_out += "ambiguous (" + std::to_string(matches.size()) + "):\n";
			for (const auto& s : matches)
				_out += "  " + s.displayName + " | " + s.fileName + "\n";
			_out += "give exact fileName\n";
			return;
		}
		if (!popInventoryStates(game)) { _out += "err: close inventory first\n"; return; }
		SDL_Color* pal = game->getStates().back()->getPalette();
		game->pushState(new LoadGameState(OPT_MENU, matches[0].fileName, pal));
		_out += "ok loading: " + matches[0].displayName + " (" + matches[0].fileName + ")\n";
		return;
	}

	if (line.compare(0, 4, "save") == 0)
	{
		if (!game->getSavedGame()) { _out += "err: no active game\n"; return; }
		OptionsOrigin origin = topBattle(game) ? OPT_BATTLESCAPE : OPT_GEOSCAPE;
		SDL_Color* pal = game->getStates().back()->getPalette();
		game->pushState(new SaveGameState(origin, SAVE_QUICK, pal));
		_out += "ok quicksave queued\n";
		return;
	}

	// ufopaedia <substr>: kayitli ufopaedia makalelerini substring filtresiyle
	// doker (mod makalelerinin kayit + bolum + metin teyidi icin).
	if (line.compare(0, 9, "ufopaedia") == 0)
	{
		std::string filt = line.size() > 9 ? line.substr(9) : "";
		while (!filt.empty() && filt[0] == ' ') filt.erase(0, 1);
		const std::vector<std::string>& ids = game->getMod()->getUfopaediaList();
		int shown = 0;
		for (size_t i = 0; i < ids.size(); ++i)
		{
			if (!filt.empty() && ids[i].find(filt) == std::string::npos)
				continue;
			ArticleDefinition* a = game->getMod()->getUfopaediaArticle(ids[i]);
			if (!a) continue;
			_out += ids[i] + " | section=" + a->section
				+ " | pages=" + std::to_string(a->getNumberOfPages())
				+ " | text0=" + a->getTextForPage(0);
			std::string resolved = game->getLanguage()->getString(a->getTextForPage(0));
			_out += " | resolved0=\"" + resolved.substr(0, 60) + "\"\n";
			++shown;
		}
		_out += "count=" + std::to_string(shown) + "\n";
		return;
	}

	// research <articleId>: mark a research article as completed (for testing).
	if (line.compare(0, 8, "research") == 0)
	{
		if (!game->getSavedGame()) { _out += "err: no active game\n"; return; }
		std::string id = line.size() > 8 ? line.substr(8) : "";
		while (!id.empty() && id[0] == ' ') id.erase(0, 1);
		if (id.empty()) { _out += "err: usage research <articleId>\n"; return; }
		// Check if the ufopaedia article exists (for validation).
		ArticleDefinition* ad = game->getMod()->getUfopaediaArticle(id, false);
		if (!ad) { _out += "err: unknown article " + id + "\n"; return; }
		// Get the research rule by the same ID.
		const RuleResearch* research = game->getMod()->getResearch(id, false);
		if (!research) { _out += "err: no research rule for " + id + "\n"; return; }
		if (game->getSavedGame()->isResearched(research, false)) { _out += "ok: already\n"; return; }
		// Get a base to attribute the research to (first base).
		Base* base = nullptr;
		const auto* bases = game->getSavedGame()->getBases();
		if (bases && !bases->empty())
			base = bases->front();
		game->getSavedGame()->addFinishedResearch(research, game->getMod(), base, false);
		_out += "ok researched " + id + "\n";
		return;
	}

	if (line.compare(0, 9, "newbattle") == 0)
	{
		NewBattleState* nb = topNewBattle(game);
		if (!nb) { _out += "err: not in NewBattleState (click New Battle first)\n"; return; }
		std::string rest = line.size() > 10 ? line.substr(10) : "";
		while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
		if (rest == "missions")
		{
			const std::vector<std::string>& mt = nb->getMissionTypes();
			for (size_t i = 0; i < mt.size(); ++i)
				_out += std::to_string(i) + " " + mt[i] + " | " + std::string(game->getLanguage()->getString(mt[i])) + "\n";
			return;
		}
		if (rest.compare(0, 8, "mission ") == 0)
		{
			std::string name = rest.substr(8);
			while (!name.empty() && name[name.size()-1] == ' ') name.erase(name.size()-1, 1);
			_out += nb->setMissionByName(name) ? ("ok: " + name + "\n") : ("err: no such mission: " + name + "\n");
			return;
		}
		if (rest.compare(0, 11, "difficulty ") == 0)
		{
			int idx = std::atoi(rest.substr(11).c_str());
			if (idx < 0 || idx > 4) { _out += "err: difficulty 0=beginner .. 4=superhuman\n"; return; }
			nb->setDifficultyIndex((size_t)idx);
			_out += "ok: difficulty " + std::to_string(idx) + "\n";
			return;
		}
		if (rest.compare(0, 6, "armor ") == 0)
		{
			// T27: override generated soldiers' armor rule (empty name resets).
			std::string name = rest.substr(6);
			while (!name.empty() && name[name.size()-1] == ' ') name.erase(name.size()-1, 1);
			nb->setArmorOverride(name);
			_out += "ok: armorOverride=" + (name.empty() ? std::string("<default>") : name) + "\n";
			return;
		}
		if (rest == "crafts")
		{
			const std::vector<std::string>& ct = nb->getCraftTypes();
			for (size_t i = 0; i < ct.size(); ++i)
				_out += std::to_string(i) + " " + ct[i] + " | soldiers=" +
					std::to_string(game->getMod()->getCraft(ct[i])->getMaxSoldiers()) + "\n";
			return;
		}
		if (rest.compare(0, 6, "craft ") == 0)
		{
			// T28: pick quick-battle craft (elite small-team inserters).
			std::string name = rest.substr(6);
			while (!name.empty() && name[name.size()-1] == ' ') name.erase(name.size()-1, 1);
			_out += nb->setCraftByName(name) ? ("ok: " + name + "\n") : ("err: no such craft: " + name + "\n");
			return;
		}
		_out += "err: usage newbattle missions | mission <name> | difficulty <0-4> | armor <armorRule|''> | crafts | craft <name>\n";
		return;
	}

	if (line.compare(0, 7, "newgame") == 0)
	{
		if (topBattle(game)) { _out += "err: in battle; load/quit first\n"; return; }
		if (!popInventoryStates(game)) { _out += "err: close inventory first\n"; return; }
		char dtok[32] = {0}; int iron = 0;
		int cnt = std::sscanf(line.c_str(), "newgame %31s %d", dtok, &iron);
		GameDifficulty diff = DIFF_VETERAN;
		std::string dn = "veteran";
		if (cnt >= 1 && dtok[0])
		{
			std::string d = dtok;
			for (auto& c : d) c = (char)std::tolower((unsigned char)c);
			if      (d == "beginner")    { diff = DIFF_BEGINNER;    dn = d; }
			else if (d == "experienced") { diff = DIFF_EXPERIENCED; dn = d; }
			else if (d == "veteran")     { diff = DIFF_VETERAN;     dn = d; }
			else if (d == "genius")      { diff = DIFF_GENIUS;      dn = d; }
			else if (d == "superhuman")  { diff = DIFF_SUPERHUMAN;  dn = d; }
			else { _out += "err: difficulty = beginner|experienced|veteran|genius|superhuman\n"; return; }
		}
		game->resetTouchButtonFlags();
		SavedGame* save = game->getMod()->newSave(diff);
		save->setDifficulty(diff);
		save->setIronman(iron != 0);
		game->setSavedGame(save);
		GeoscapeState* gs = new GeoscapeState;
		game->setState(gs);
		gs->init();
		Base* base = game->getSavedGame()->getBases()->back();
		if (base)
		{
			// template leaves the base at 0,0 (globe-hidden); give it the same
			// visible spot the shipped test1 save uses, so it renders on the globe.
			if (base->getMarker() == -1)
			{
				const double lon = -0.9, lat = 0.08;
				base->setLongitude(lon);
				base->setLatitude(lat);
				for (Craft* c : *base->getCrafts())
				{
					c->setLongitude(lon);
					c->setLatitude(lat);
				}
			}
			base->calculateServices(save);
			if (base->getName().empty())
				base->setName("Command");
		}
		std::string blog = base ? (std::to_string((int)base->getLongitude()) + "," + std::to_string((int)base->getLatitude())) : "none";
		_out += "ok new game (" + dn + (iron ? " ironman" : "") + ") base@" + blog + "\n";
		return;
	}

	_out += "err: unknown\n";
}

}
