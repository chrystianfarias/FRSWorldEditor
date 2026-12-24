#pragma once

#include <string>
#include <vector>

// The import of Assetto Corsa tracks checked with no window:
//
//   FRSWorldEditor.exe --track-selftest <game folder> <region> <a.kn5> [<b.kn5> ...]
//
// Brings the files in, opens the region again and checks what was written the
// way the game will use it: every section parses, no model passes the vertex
// limit, no zone overlaps another, every zone loads its own collision and
// what lies around it inside the streaming pool, and a drive from the city
// over the whole track never leaves the zones. Then the import is taken out
// and the region must be as it was. The result goes to the log and the exit
// code (0 = passed). tests/make_test_game.py makes a game folder to run it on.
int RunTrackSelfTest(const std::wstring& gameFolder, const std::wstring& region, const std::vector<std::wstring>& files);
