#pragma once

#include <string>

// Launch music: an MP3 of the player's choice (ux0:data/burnout/musique_lancement.mp3
// on the Vita, musique_lancement.mp3 next to the game on PC) played from the
// moment the sound starts. It fades out as soon as the game starts one of its
// own music tracks, or stops at the end of the file. No file: nothing happens.
namespace burnout::launch_music {

// Starts the music if `path` opens (the sound must already be on). Returns
// whether it plays.
bool start(const std::string &path);

// Fades the music out over about a second and a half (no-op once stopped).
void fade_out();

} // namespace burnout::launch_music
