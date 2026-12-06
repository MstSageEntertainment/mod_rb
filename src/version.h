/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - its version (v1 gate item 12). The one place the version is set;
 * the build adds the Subversion revision (build/modrb_build.h, written by
 * cmake/revision.cmake at every build) and, on Windows, a VERSIONINFO
 * resource from both. No Ruby headers (both sides include it).
 *
 * Trunk is 1.0.0-dev until v1.0.0 is tagged. After it: trunk holds the
 * production releases, branches/develop the next feature release
 * (1.1.0-dev), branches/features/<name> each piece of work off develop;
 * tags come from trunk, and fixes to a release are made on trunk and merged
 * back into develop (the vault's "mod_rb release").
 */

#ifndef MODRB_VERSION_H
#define MODRB_VERSION_H

#define MODRB_VERSION_MAJOR 1
#define MODRB_VERSION_MINOR 0
#define MODRB_VERSION_PATCH 0
/* "-dev" on trunk and branches between releases, "" only on a tag. */
#define MODRB_VERSION_SUFFIX "-dev"

#define MODRB_STR_(x) #x
#define MODRB_STR(x) MODRB_STR_(x)
#define MODRB_VERSION                                                          \
    MODRB_STR(MODRB_VERSION_MAJOR)                                             \
    "." MODRB_STR(MODRB_VERSION_MINOR) "." MODRB_STR(MODRB_VERSION_PATCH)      \
        MODRB_VERSION_SUFFIX

#endif /* MODRB_VERSION_H */
