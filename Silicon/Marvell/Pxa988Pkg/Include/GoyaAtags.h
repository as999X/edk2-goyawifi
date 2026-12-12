/** @file
  S-Boot's ATAG list, as saved by Header/FdHeader.S at FD_BASE + 0x800.

  S-Boot starts the "kernel" (this firmware) with r2 = ATAG list. The FD
  header copies 2040 bytes of it to FD_BASE + 0x808, writes the original
  pointer to FD_BASE + 0x804 and 'ATAG' to FD_BASE + 0x800 once done.
  The FD region is reserved in the UEFI memory map, so this survives to BDS.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef GOYA_ATAGS_H_
#define GOYA_ATAGS_H_

#include <Base.h>

#define GOYA_ATAG_SAVE       0x10008800U
#define GOYA_ATAG_MAGIC      0x47415441U   // 'ATAG'
#define GOYA_ATAG_BYTES      0x7F8U
#define GOYA_ATAG_NONE       0x00000000U
#define GOYA_ATAG_CMDLINE    0x54410009U

/** Command line S-Boot passed, or NULL. */
STATIC inline
CONST CHAR8 *
GoyaSbootCmdline (
  VOID
  )
{
  volatile UINT32  *Save = (volatile UINT32 *)(UINTN)GOYA_ATAG_SAVE;
  UINT32           *Tag, *End;
  CHAR8            *Cmd;
  UINTN            Max, Index;

  if (Save[0] != GOYA_ATAG_MAGIC) {
    return NULL;
  }

  Tag = (UINT32 *)(UINTN)(GOYA_ATAG_SAVE + 8);
  End = (UINT32 *)(UINTN)(GOYA_ATAG_SAVE + 8 + GOYA_ATAG_BYTES);

  while (Tag + 2 <= End && Tag[0] >= 2) {        // Tag[0] = size in words, Tag[1] = tag
    if (Tag + Tag[0] > End) {
      return NULL;
    }

    if (Tag[1] == GOYA_ATAG_CMDLINE) {
      Cmd = (CHAR8 *)(Tag + 2);
      Max = (Tag[0] - 2) * 4;
      for (Index = 0; Index < Max; Index++) {
        if (Cmd[Index] == '\0') {
          return Cmd;
        }
      }

      return NULL;                               // not terminated inside the tag
    }

    Tag += Tag[0];
  }

  return NULL;
}

/** TRUE if Cmd contains Tok as a whole space-separated word. */
STATIC inline
BOOLEAN
GoyaCmdlineHasToken (
  IN CONST CHAR8  *Cmd,
  IN CONST CHAR8  *Tok
  )
{
  UINTN  N, I;

  if (Cmd == NULL) {
    return FALSE;
  }

  for (N = 0; Tok[N] != '\0'; N++) {
  }

  while (*Cmd != '\0') {
    while (*Cmd == ' ') {
      Cmd++;
    }

    for (I = 0; I < N && Cmd[I] == Tok[I]; I++) {
    }

    if (I == N && (Cmd[N] == ' ' || Cmd[N] == '\0')) {
      return TRUE;
    }

    while (*Cmd != ' ' && *Cmd != '\0') {
      Cmd++;
    }
  }

  return FALSE;
}

/** S-Boot decided this is a charger (LPM) start: same tokens the 4.19 kernel checks. */
STATIC inline
BOOLEAN
GoyaSbootChargerStart (
  VOID
  )
{
  CONST CHAR8  *Cmd = GoyaSbootCmdline ();

  return GoyaCmdlineHasToken (Cmd, "lpcharge=1") ||
         GoyaCmdlineHasToken (Cmd, "androidboot.mode=charger") ||
         GoyaCmdlineHasToken (Cmd, "lpm_boot=1");
}

#endif
