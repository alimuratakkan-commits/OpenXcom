/*
 * Agent UI bridge: exposes the live UI tree (state stack + surfaces of the
 * top state) over a localhost TCP socket, and injects synthetic input events
 * through SDL_PushEvent so they travel the engine's real handler chain.
 *
 * Disabled unless Options::agentBridgePort > 0. No threads: update() is
 * called once per frame from Game::run() on the main thread.
 *
 * Line protocol (newline-terminated commands):
 *   dump            -> one line of compact JSON describing the UI tree
 *   click <x> <y>   -> motion + left button down/up at (x,y)
 *   key <name>      -> key down/up (return, escape, space, tab, arrows, a-z, 0-9)
 */
#ifndef UIBRIDGE_H
#define UIBRIDGE_H

#include <string>
#include <map>
#include <deque>

namespace OpenXcom
{

class Game;

class UiBridge
{
public:
	static UiBridge& instance();
	/// Called every frame from the game loop; services the socket.
	void update(Game* game);
	/// Engine hook: append a structured battle event (JSON line) for "events".
	void battleEvent(const std::string& json);

private:
	UiBridge() : _listen(-1), _client(-1) { }
	~UiBridge();
	UiBridge(const UiBridge&) = delete;
	UiBridge& operator=(const UiBridge&) = delete;

	void open();
	void closeClient();
	void handle(Game* game, const std::string& line);
	void flush();

	int _listen;
	int _client;
	/// Last rendered ASCII map grid per z-level (for "map diff").
	std::map<int, std::string> _lastMaps;
	/// Ring buffer of structured battle events (JSON lines), max 300.
	std::deque<std::string> _events;
	std::string _in;
	std::string _out;
};

}

#endif
