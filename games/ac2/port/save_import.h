/*
 * Armored Core 2: brings PS2 saves into the port's memory card folder.
 *
 * A card image (.mcd, .mc2, .ps2) or a .psu dropped into memcard/ is unpacked
 * into the folder-per-save layout the port reads, the first time the game
 * looks at the card.
 */

#ifndef AC2_PORT_SAVE_IMPORT_H
#define AC2_PORT_SAVE_IMPORT_H

#include <filesystem>

namespace ac2 {

/* Unpacks every card image and .psu lying directly in `card`, then moves the
   originals to `card`-imported. Saves already there are never overwritten.
   Returns how many saves were added. */
int ImportSaves(const std::filesystem::path& card);

void RegisterSaveImport();

}  // namespace ac2

#endif  /* AC2_PORT_SAVE_IMPORT_H */
