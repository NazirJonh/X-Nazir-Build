/* SPDX-FileCopyrightText: 2010 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup GHOST
 */

#include <map>
#include <optional>
#include <sstream>

#include "GHOST_SystemPathsUnix.hh"

#include "GHOST_Debug.hh"

/* For timing. */
#include <sys/time.h>
#include <unistd.h>

#include <pwd.h> /* For get home without use `getenv()`. */
#include <string>

using std::string;

#ifdef PREFIX
static const char *static_path = PREFIX "/share";
#else
static const char *static_path = nullptr;
#endif

#if defined(PREFIX) && defined(BLENDER_INSTALL_LIBDIR)
static const char *static_libs_path = PREFIX "/" BLENDER_INSTALL_LIBDIR;
#else
static const char *static_libs_path = nullptr;
#endif

GHOST_SystemPathsUnix::GHOST_SystemPathsUnix() = default;

GHOST_SystemPathsUnix::~GHOST_SystemPathsUnix() = default;

const char *GHOST_SystemPathsUnix::getSystemDir(int /*version*/, const char *versionstr) const
{
  /* no prefix assumes a portable build which only uses bundled scripts */
  if (static_path) {
    static string system_path = string(static_path) + "/blender/" + versionstr;
    return system_path.c_str();
  }

  return nullptr;
}

const char *GHOST_SystemPathsUnix::getSystemLibsDir(int /*version*/, const char *versionstr) const
{
  if (static_libs_path) {
    static string system_libs_path = string(static_libs_path) + "/blender/" + versionstr;
    return system_libs_path.c_str();
  }

  return nullptr;
}

/**
 * See docstring & code-comments for #BLI_dir_home which matches this functionality.
 */
static const char *home_dir_get()
{
  const char *home_dir = getenv("HOME");
  if (home_dir == nullptr) {
    if (const passwd *pwuser = getpwuid(getuid())) {
      home_dir = pwuser->pw_dir;
    }
  }
  return home_dir;
}

const char *GHOST_SystemPathsUnix::getUserDir(int version, const char *versionstr) const
{
  /* Cache one path per version string, not per version number: the same version can be
   * requested with this build's own directory name and with the stock one (for example
   * `5.2_XBLEND` and `5.2`). Caching by version alone would return whichever of the two was
   * asked for first, silently redirecting all later lookups to the wrong directory. */
  static std::map<std::string, std::string> user_paths;
  const std::string key = std::to_string(version) + ":" + versionstr;
  const auto found = user_paths.find(key);
  if (found != user_paths.end()) {
    return found->second.c_str();
  }

  std::string user_path;
  if (version < 264) {
    const char *home = home_dir_get();
    if (home) {
      user_path = string(home) + "/.blender/" + versionstr;
    }
  }
  else {
    const char *home = getenv("XDG_CONFIG_HOME");
    if (home) {
      user_path = string(home) + "/blender/" + versionstr;
    }
    else {
      home = home_dir_get();
      if (home) {
        user_path = string(home) + "/.config/blender/" + versionstr;
      }
    }
  }

  auto [it, _inserted] = user_paths.emplace(key, std::move(user_path));
  return it->second.empty() ? nullptr : it->second.c_str();
}

std::optional<std::string> GHOST_SystemPathsUnix::getUserSpecialDir(
    GHOST_TUserSpecialDirTypes type) const
{
  const char *type_str;

  switch (type) {
    case GHOST_kUserSpecialDirDesktop:
      type_str = "DESKTOP";
      break;
    case GHOST_kUserSpecialDirDocuments:
      type_str = "DOCUMENTS";
      break;
    case GHOST_kUserSpecialDirDownloads:
      type_str = "DOWNLOAD";
      break;
    case GHOST_kUserSpecialDirMusic:
      type_str = "MUSIC";
      break;
    case GHOST_kUserSpecialDirPictures:
      type_str = "PICTURES";
      break;
    case GHOST_kUserSpecialDirVideos:
      type_str = "VIDEOS";
      break;
    case GHOST_kUserSpecialDirCaches: {
      const char *cache_dir = getenv("XDG_CACHE_HOME");
      if (cache_dir) {
        return cache_dir;
      }

      /* If `XDG_CACHE_HOME` is not set, then `$HOME/.cache is used`. */
      const char *home_dir = home_dir_get();
      if (home_dir == nullptr) {
        return std::nullopt;
      }
      return string(home_dir) + "/.cache";
    }
    default:
      GHOST_ASSERT(
          false,
          "GHOST_SystemPathsUnix::getUserSpecialDir(): Invalid enum value for type parameter");
      return std::nullopt;
  }

  /* Pipe `stderr` to `/dev/null` to avoid error prints. We will fail gracefully still. */
  string command = string("xdg-user-dir ") + type_str + " 2> /dev/null";

  FILE *fstream = popen(command.c_str(), "r");
  if (fstream == nullptr) {
    return std::nullopt;
  }
  std::stringstream path_stream;
  while (!feof(fstream)) {
    char c = fgetc(fstream);
    /* `xdg-user-dir` ends the path with '\n'. */
    if (c == '\n') {
      break;
    }
    path_stream << c;
  }
  if (pclose(fstream) == -1) {
    perror("GHOST_SystemPathsUnix::getUserSpecialDir failed at pclose()");
    return std::nullopt;
  }

  std::string path = path_stream.str();
  return path[0] ? std::optional(path) : std::nullopt;
}

const char *GHOST_SystemPathsUnix::getBinaryDir() const
{
  return nullptr;
}

void GHOST_SystemPathsUnix::addToSystemRecentFiles(const char * /*filename*/) const
{
  /* TODO: implement for X11 */
}
