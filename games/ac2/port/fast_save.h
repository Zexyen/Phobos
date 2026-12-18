/*
 * Armored Core 2: fast memory card save/load operations.
 */

#ifndef AC2_PORT_FAST_SAVE_H
#define AC2_PORT_FAST_SAVE_H

namespace ac2 {

/* Registers the host override that steps AC2's memory card wrapper state
   machine (F_0027D7E8) through queued libmc/mcserv operations in a single call
   instead of stalling across ~260 video frames of 1 KB chunked writes. */
void RegisterFastSaveOverrides();

}  // namespace ac2

#endif  /* AC2_PORT_FAST_SAVE_H */
