/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 MstSage Entertainment */

/*
 * mod_rb - its version (v1 gate item 12). The one place the version is set;
 * the build adds the Subversion revision (build/modrb_build.h, written by
 * cmake/revision.cmake at every build) and, on Windows, a VERSIONINFO
 * resource from both. No Ruby headers (both sides include it).
 *
 * Since v1.0.0: trunk holds the last release with no suffix (1.0.0), or
 * the next patch with "-dev" while a fix is made there (1.0.1-dev);
 * branches/develop holds the next feature release with "-dev" (1.1.0-dev);
 * branches/features/<name> are copied from develop and merged back into it.
 * Tags are copied from trunk only. Fixes to a release are made on trunk and
 * merged back into develop, which keeps its own version here. Before v1 the
 * version was 0.y.0 on trunk, y counting the finished v1 gate items. The
 * procedures are in RELEASING.md.
 */

#ifndef MODRB_VERSION_H
#define MODRB_VERSION_H

#define MODRB_VERSION_MAJOR 1
#define MODRB_VERSION_MINOR 1
#define MODRB_VERSION_PATCH 0
/* "-dev" between releases; "" on a release (its tag, and trunk after it). */
#define MODRB_VERSION_SUFFIX ""

#define MODRB_STR_(x) #x
#define MODRB_STR(x) MODRB_STR_(x)
#define MODRB_VERSION                                                          \
    MODRB_STR(MODRB_VERSION_MAJOR)                                             \
    "." MODRB_STR(MODRB_VERSION_MINOR) "." MODRB_STR(MODRB_VERSION_PATCH)      \
        MODRB_VERSION_SUFFIX

#endif /* MODRB_VERSION_H */
