// Unpacks mod downloads dropped into the mods folder as .zip files, and Retro Rewind's update zips.
#pragma once

#include <string>

namespace mkw::zipx {

// Extracts `zip` (stored or deflated entries; no Zip64 or encryption) into `dest`, which must not
// exist yet. A single folder wrapping everything is unwrapped, so "Mod.zip/Mod/riivolution" lands
// as "Mod/riivolution". Entries with absolute or ".." paths fail the whole extraction. On failure
// nothing is left at `dest` and `error` says why.
bool Extract(const std::string& zip, const std::string& dest, std::string& error);

// Writes the entries under `prefix` ("RetroRewind6/") into the existing folder `dest`, without the
// prefix, replacing files already there. The entry named `last` (after the prefix) is written last,
// so a stop part-way leaves it old and the update is simply applied again. Returns the number of
// files written, or -1 with `error` set (files written before the failure stay).
int ExtractInto(const std::string& zip, const std::string& prefix, const std::string& dest, const std::string& last,
                std::string& error);

}  // namespace mkw::zipx
