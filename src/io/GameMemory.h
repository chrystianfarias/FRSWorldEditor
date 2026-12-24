#pragma once
// How much memory the game has for streaming a map, and the 4 GB patch.
//
// SPEED2.EXE is a 32-bit program without the "large address aware" flag, so
// Windows gives it 2 GB. The FRS World Loader then keeps the track streaming
// pool at 120000 KiB; with the flag (the well-known "4 GB patch") the game
// gets 4 GB on a 64-bit Windows and the loader doubles the pool to 240000 KiB.
// A big map streams in pieces sized against that pool (io/TrackImport.h).

#include <string>

namespace io {

// Whether the game's SPEED2.EXE has the 4 GB flag. False when it cannot be read.
bool GameIsLargeAddressAware(const std::wstring& gameFolder, bool* readable = nullptr);

// Sets the flag (and the header checksum) in SPEED2.EXE, after copying the
// file to SPEED2.EXE.frs-backup once. Nothing else in the file changes.
bool MakeGameLargeAddressAware(const std::wstring& gameFolder, std::wstring& message);

// The track streaming pool the game will have, in MiB: [Limits]
// StreamingPoolKiB in scripts\FRSWorldLoader.ini when it is set, else what the
// loader picks (240000 KiB with the 4 GB flag, 120000 without).
unsigned StreamingPoolMiB(const std::wstring& gameFolder);

// What one zone of an imported map may load at a quality (0 low, 1 balanced,
// 2 high): a share of the pool small enough that the zone the car is in and
// the one it drives into fit together, with room left over.
unsigned ZoneBudgetMiB(const std::wstring& gameFolder, int quality);

} // namespace io
