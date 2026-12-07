/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - its version (v1 gate item 12). The one place the version is set;
 * the build adds the Subversion revision (build/modrb_build.h, written by
 * cmake/revision.cmake at every build) and, on Windows, a VERSIONINFO
 * resource from both. No Ruby headers (both sides include it).
 *
 * Before v1 the version is 0.y.z: y counts the finished v1 gate items, z
 * stays 0 (patch releases fix a released version), and trunk carries the
 * coming minor with "-dev" (0.13.0-dev while the 13th item is open). When
 * that item is finished, trunk is released and tagged as 0.13.0, then moves
 * to 0.14.0-dev; v1.0.0 is the tag once the gate is met. After it: trunk
 * holds the production releases, branches/develop the next feature release
 * (1.1.0-dev), branches/features/<name> each piece of work off develop;
 * tags come from trunk, and fixes to a release are made on trunk and merged
 * back into develop (the vault's "mod_rb release").
 */

#ifndef MODRB_VERSION_H
#define MODRB_VERSION_H

#define MODRB_VERSION_MAJOR 0
#define MODRB_VERSION_MINOR 14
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
