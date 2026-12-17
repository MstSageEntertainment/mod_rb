# Releasing mod_rb

mod_rb is kept in Subversion. In the commands below, `^/` is the repository
root.

## Version scheme

- **`src/version.h`** is the one place the version is set
  (`MODRB_VERSION_MAJOR`, `_MINOR`, `_PATCH`, `MODRB_VERSION_SUFFIX`).
- **The revision:** at every build, `cmake/revision.cmake` adds the
  Subversion revision of the source tree to `build/modrb_build.h`:
  - `64`: a clean single revision;
  - `64M`: local changes;
  - `63:64`: a mixed working copy;
  - `unknown`: an export, or no `svnversion`.
- **A `-dev` suffix** marks a development build, never a release; the
  revision tells such builds apart. Only a tag has no suffix.
- **Semantic versioning:** after v1.0.0, MAJOR for breaking changes, MINOR
  for new features (performance work included), PATCH for fixes only.
- **Before v1.0.0** the version is `0.y.z`:
  - y counts the finished items of the v1 gate (the list of what v1 must
    have);
  - z stays 0, because a patch fixes a released version;
  - trunk carries the coming minor with `-dev` (`0.13.0-dev` while the
    13th item is open);
  - when that item is finished, trunk is released and tagged as `0.y.0`
    ([below](#releasing-a-0y-version-before-v100));
  - v1.0.0 is tagged once the whole gate is met.

  Versions before `0.13.0` were never tagged, and no tags are made for them
  afterwards.

The version shows in three places. It is never in the `Server` header,
because httpd's default `ServerTokens Full` would advertise it to every
client.

- **The startup notice** in the error log, from the parent:
  `mod_rb 0.13.0-dev (r72), built <date> with <compiler>`.
- **`ModRb::VERSION` and `ModRb::REVISION`:** frozen Strings, defined before
  the app loads.
- **On Windows, the DLL's version resource:**
  - FileVersion and ProductVersion `0.13.0-dev r72`;
  - numeric `0.13.0.72`;
  - flags: prerelease for a suffix, private build for a modified, mixed or
    unknown tree.

## Branches

**Until v1.0.0** everything is committed to trunk, at the next `0.y.0-dev`.
The `0.y.0` tags are copied from trunk.

**After v1.0.0:**

- `trunk`: production releases only. It holds the last released version
  (`1.0.0`), or the next patch with `-dev` (`1.0.1-dev`) while a fix is being
  prepared.
- `branches/develop`: active development, at the next feature release with
  `-dev` (`1.1.0-dev`).
- `branches/features/<name>`: one branch per piece of work, copied from
  develop and merged back into it.
- `tags/vX.Y.Z`: copied from trunk only, never changed afterwards.

## The release check

`test/release-check.ps1` is the gate for every tag:

```powershell
pwsh -File test\release-check.ps1 [-Only s,...] [-Skip s,...] [-NoWsl] [-AllowDirty] [-Tag] [-Out DIR] [-Fns DIR]
```

`-Fns` names the folder that holds `vsdev.ps1`, the script that sets up the
MSVC environment; without it, the `MODRB_FNS` environment variable is used.
If neither leads to a `vsdev.ps1`, the check stops before its first step.

It runs these steps, one at a time:

| Step | What it checks |
|---|---|
| preflight | a clean working copy and the toolchain; with `-Tag`, also no version suffix and a single clean revision |
| build | no warnings; the DLL's ProductVersion matches `version.h` and `svnversion` |
| format | the sources match `.clang-format` |
| boundary | the Ruby C API stays in `rb_vm.c` and `rb_rack.c` |
| exports | the module exports `rb_module` only |
| config | `httpd -t` on generated configs: a `RubyPassEnv` source written as `${...}` or undefined, or a `RubyEnv`/`RubyPassEnv` name written as `${...}`, is refused without printing the value; the correct form passes; a started instance logs a count of variables, never a name |
| rows-win | the test app's rows on Windows, plus the startup version line |
| file-win | the test app loaded as a Ruby file (`-D FILE_MODE`) on a subset of the rows: each passes, the log names the Ruby file and shows no config.ru-mode line, and the app's own Gemfile is the one in use |
| lint-win | the rows under `Rack::Lint` |
| crash-win | crash counting on Windows; the counter directory refused as a junction, and a held lock waited for 10 s at most |
| handles-win | 20 workers killed on the Windows fixture leave no handle to a thread that has ended |
| linux-event, linux-prefork | the rows on Linux under both MPMs |

Then it prints a `sudo` command for `test/rails/check/linux-root.sh`: the
Linux rows with a root parent and an unprivileged `User`, under both MPMs.
Run that command, then feed its output back:

```powershell
pwsh -File test\release-check.ps1 -RootResult <file>
```

This also checks that the root run was made on the same revision. The exit
codes:

- 0: every step passed;
- 1: any step failed;
- 2: only the root run is missing.

The script assumes the project's test machine: a WSL distribution named
`archlinux` for the Linux steps, results under `C:\var\log\mod_rb-release\`,
and a machine-wide timing lock. Adjust those before using it elsewhere.

## Releasing a 0.y version (before v1.0.0)

When a v1 gate item is finished, after its last commit:

1. **Set the version:** in `src/version.h`, drop the suffix (`""`), so
   `0.13.0-dev` becomes `0.13.0` when the 13th item closes; commit
   "Version 0.13.0".
2. **Release check** on that revision: `release-check.ps1 -Tag`, then the
   root run and `-RootResult`. Every step must pass; keep the run's results
   folder.
3. **Tag:**

   ```
   svn copy ^/trunk@<rev> ^/tags/v0.13.0 -m "Tag v0.13.0"
   ```

4. **Trunk:** set the next minor with `-dev` (`0.14.0-dev`); commit "Trunk
   is 0.14.0-dev".
5. **Record** the tag, its revision, the release-check folder and each
   platform's module hash.

The item that completes the gate is released as v1.0.0 instead (below).

## Tagging v1.0.0 (from trunk, once)

1. **Set the version:** in `src/version.h`, `MODRB_VERSION_MAJOR 1`,
   `_MINOR 0`, `_PATCH 0` and `MODRB_VERSION_SUFFIX ""`; commit
   "Version 1.0.0".
2. **Release check** on that revision: `release-check.ps1 -Tag`, then the
   root run and `-RootResult`. Every step must pass; keep the run's results
   folder.
3. **Tag:**

   ```
   svn copy ^/trunk@<rev> ^/tags/v1.0.0 -m "Tag v1.0.0"
   ```

4. **Open develop:**

   ```
   svn copy ^/trunk ^/branches/develop -m "Branch develop from v1.0.0"
   svn switch ^/branches/develop
   ```

   Set the version to `1.1.0-dev`; commit "develop is 1.1.0-dev". Trunk
   stays at `1.0.0`.
5. **Record** the tag, its revision, the release-check folder and each
   platform's module hash.

## Day-to-day work after v1.0.0

1. **Start a piece of work:**

   ```
   svn copy ^/branches/develop ^/branches/features/<name> -m "Feature <name> from develop"
   svn switch ^/branches/features/<name>
   ```

   Commit there. While the branch lives, keep it current with
   `svn merge ^/branches/develop`.
2. **When it is done,** in a develop working copy:
   - `svn merge ^/branches/features/<name>`;
   - build, run the release check;
   - commit "Merge feature <name> into develop";
   - `svn delete ^/branches/features/<name>`.
3. **Small changes** that need no branch may go straight to develop.

## A feature release (e.g. 1.1.0)

1. **Merge develop into trunk:** in a trunk working copy,
   `svn merge ^/branches/develop`. In `src/version.h` take the release
   version, `1.1.0` with suffix `""`. Commit "Merge develop into trunk for
   1.1.0".
2. **Release check** on that trunk revision: `-Tag` plus the root run. Every
   step must pass.
3. **Tag:** `svn copy ^/trunk@<rev> ^/tags/v1.1.0 -m "Tag v1.1.0"`.
4. **Develop:** set `1.2.0-dev` on develop; commit. Record as for v1.0.0.

## A fix to a release (e.g. 1.0.1)

1. **On trunk** (or a short branch copied from trunk and merged back into
   it): set `1.0.1-dev` first, make the fix, build and check, commit.
2. **Release:**
   - set the suffix to `""` (`1.0.1`); commit "Version 1.0.1";
   - `release-check.ps1 -Tag` plus the root run;
   - `svn copy ^/trunk@<rev> ^/tags/v1.0.1 -m "Tag v1.0.1"`.
3. **Merge back into develop:** in a develop working copy,
   `svn merge ^/trunk` (or `-c` the fix's revisions). Keep develop's own
   version in `src/version.h` (`1.x.0-dev`). Build, run the release check,
   commit "Merge 1.0.1 fixes into develop".
