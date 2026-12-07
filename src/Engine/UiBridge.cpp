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
