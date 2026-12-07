/*
 * Agent UI bridge implementation. See UiBridge.h for the protocol.
 */
#include "UiBridge.h"
#include "Game.h"
#include "State.h"
#include "Options.h"
#include "Surface.h"
#include "InteractiveSurface.h"
#include "../Interface/Window.h"
#include "../Interface/TextButton.h"
#include "../Interface/TextList.h"
#include "../Interface/Text.h"
#include "../Savegame/SavedGame.h"
#include "../Savegame/Ufo.h"
#include "../Savegame/Craft.h"
#include "../Savegame/AlienMission.h"
#include "../Savegame/MissionSite.h"
#include "../Savegame/Base.h"
#include "../Savegame/SavedBattleGame.h"
#include "../Savegame/BattleUnit.h"
#include "../Battlescape/BattlescapeState.h"
#include "../Battlescape/Map.h"
#include "../Battlescape/Camera.h"
#include "../Savegame/Tile.h"
#include "../Mod/MapData.h"

#include <SDL.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <cxxabi.h>
#include <cstdlib>
#include <cstring>
#include <vector>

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

void UiBridge::handle(Game* game, const std::string& line)
{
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
		out += "],\"elements\":[";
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
		SavedBattleGame* battle = game->getSavedGame()->getSavedBattle();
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
		SavedBattleGame* battle = game->getSavedGame()->getSavedBattle();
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
		SavedBattleGame* battle = game->getSavedGame()->getSavedBattle();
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
			out += ",\"wounds\":" + std::to_string(u->getFatalWounds());
			out += ",\"x\":" + std::to_string(p.x);
			out += ",\"y\":" + std::to_string(p.y);
			out += ",\"z\":" + std::to_string(p.z) + "}";
		}
		out += "]}\n";
		_out += out;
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
			out += ",\"lon\":" + std::to_string(m->getLongitude()) + "}";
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
			SDL_PushEvent(&ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONDOWN;
			ev.button.button = SDL_BUTTON_RIGHT;
			ev.button.state = SDL_PRESSED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			SDL_PushEvent(&ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONUP;
			ev.button.button = SDL_BUTTON_RIGHT;
			ev.button.state = SDL_RELEASED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			SDL_PushEvent(&ev);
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
			SDL_PushEvent(&ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONDOWN;
			ev.button.button = SDL_BUTTON_LEFT;
			ev.button.state = SDL_PRESSED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			SDL_PushEvent(&ev);
			std::memset(&ev, 0, sizeof(ev));
			ev.type = SDL_MOUSEBUTTONUP;
			ev.button.button = SDL_BUTTON_LEFT;
			ev.button.state = SDL_RELEASED;
			ev.button.x = static_cast<Sint16>(x);
			ev.button.y = static_cast<Sint16>(y);
			SDL_PushEvent(&ev);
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
		SDL_PushEvent(&ev);
		std::memset(&ev, 0, sizeof(ev));
		ev.type = SDL_KEYUP;
		ev.key.keysym.sym = sym;
		SDL_PushEvent(&ev);
		_out += "ok\n";
		return;
	}

	_out += "err: unknown\n";
}

}
