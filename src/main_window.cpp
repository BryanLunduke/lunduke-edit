// SPDX-License-Identifier: GPL-3.0-or-later

#include "main_window.hpp"
#include "application.hpp"
#include "test_hooks.hpp"

#include <cstring>

#include <giomm/cancellable.h>
#include <giomm/file.h>
#include <giomm/fileinputstream.h>
#include <glib.h>
#include <glibmm/bytes.h>
#include <glibmm/convert.h>
#include <glibmm/fileutils.h>
#include <glibmm/main.h>
#include <glibmm/miscutils.h>
#include <gtkmm/buttonbox.h>
#include <gtkmm/aboutdialog.h>
#include <gtkmm/icontheme.h>
#include <gtkmm/cssprovider.h>
#include <gtkmm/dialog.h>
#include <gtkmm/entry.h>
#include <gtkmm/filechooserdialog.h>
#include <gtkmm/fontchooserdialog.h>
#include <gtkmm/messagedialog.h>
#include <gtkmm/pagesetup.h>
#include <gtkmm/printoperation.h>
#include <gtkmm/printsettings.h>
#include <gtkmm/radiobutton.h>
#include <gtkmm/settings.h>
#include <gtkmm/stock.h>
#include <gtkmm/stylecontext.h>

#ifdef LUNDUKE_EDIT_TEST_HOOKS
#include <gdk/gdkx.h>
#endif

// GtkTextViewPrivate::layout is the first field in GTK 3.24. The public
// scroll-to-iter path only measures a couple of screens around the caret's
// current y, and unmeasured lines report a height of 0, so that y collapses
// to the top of the buffer. gtk_text_layout_validate is the same call GTK's
// incremental validator uses: it stores a real height on each line.
extern "C" {
typedef struct _GtkTextLayout GtkTextLayout;
GType gtk_text_layout_get_type(void);
gboolean gtk_text_layout_is_valid(GtkTextLayout* layout);
void gtk_text_layout_validate(GtkTextLayout* layout, gint max_pixels);
}

namespace {

GtkTextLayout* text_view_layout(Gtk::TextView& view) {
  GtkTextView* tv = GTK_TEXT_VIEW(view.gobj());
  if (tv == nullptr || tv->priv == nullptr) {
    return nullptr;
  }
  struct LayoutSlot {
    GtkTextLayout* layout;
  };
  auto* layout = reinterpret_cast<LayoutSlot*>(tv->priv)->layout;
  if (layout == nullptr ||
      !G_TYPE_CHECK_INSTANCE_TYPE(layout, gtk_text_layout_get_type())) {
    return nullptr;
  }
  return layout;
}

}  // namespace

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <exception>
#include <fstream>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <gdk/gdkx.h>
#include <gtk/gtk.h>
#include <X11/Xlib.h>

namespace lundukeedit {
namespace {

using NewlineStyle = MainWindow::NewlineStyle;

const char* kVersion = "1.1.0";
constexpr const char* kAppId = "org.lunduke.LundukeEdit";
constexpr const char* kFallbackIcon = "accessories-text-editor";

// Prefer shipped hicolor app id (Paint pattern); fall back to freedesktop
// text-editor name when Bob's artwork is not installed yet.
Glib::ustring resolve_app_icon_name() {
  auto theme = Gtk::IconTheme::get_default();
  if (theme && theme->has_icon(kAppId)) {
    return kAppId;
  }
  return kFallbackIcon;
}

std::string format_bytes(std::size_t n) {
  std::string digits = std::to_string(n);
  std::string out;
  const int len = static_cast<int>(digits.size());
  for (int i = 0; i < len; ++i) {
    if (i > 0 && (len - i) % 3 == 0) {
      out.push_back(',');
    }
    out.push_back(digits[static_cast<std::size_t>(i)]);
  }
  out += (n == 1) ? " byte" : " bytes";
  return out;
}

constexpr std::size_t kDefaultMaxOpenBytes = 32u * 1024u * 1024u;
constexpr std::size_t kDefaultMaxPasteBytes = 32u * 1024u * 1024u;
// Files above the 32 MiB confirm threshold may still be opened, up to this
// ceiling. There is no "open anyway" past it: the UI thread must not read
// an unbounded file into a GtkTextBuffer.
constexpr std::size_t kDefaultMaxOpenHardBytes = 64u * 1024u * 1024u;
constexpr int kMaxColumnWalk = 4096;
constexpr int kLongLineChars = 4000;
// A line longer than this is shown split into display lines (round 9 E-2).
// GtkTextView lays out a paragraph as one Pango layout, so a multi-megabyte
// line costs seconds per keystroke. Short display lines keep that cheap.
constexpr std::size_t kHugeLineChars = 20000;
constexpr std::size_t kVirtualChunk = 1000;
// Characters of a long line that stay visible around the caret. The rest is
// tagged invisible so a keystroke does not shape the whole line. 4096 is
// about the width GDK can scroll (windows stop at 32767 pixels).
constexpr int kLongLineWindow = 4096;
constexpr gsize kLoadReadBytes = 256u * 1024u;
constexpr int kFindSliceChars = 64 * 1024;
constexpr int kDefaultMaxFindHits = 10000;
constexpr int kDefaultFindChunk = 200;
// Wall-clock budget for one idle slice. g_get_monotonic_time keeps
// advancing while cpulimit has the process stopped, so a slice that
// runs for a quarter of a second of CPU becomes a one-second stall.
// Twelve milliseconds of wall time stays inside the unthrottled gap
// and cannot be stretched to a full second at 25% CPU.
constexpr gint64 kReplaceSliceUs = 12 * 1000;
constexpr gint64 kLoadSliceUs = 12 * 1000;
// Yield at least this often so a fast file still posts progress and
// returns to the main loop. The time budget above still applies.
constexpr int kReplaceSliceBytes = 256 * 1024;
// GTK validates the text layout at priority 125 and keeps that idle
// until every line is measured, which starves a default idle. 121 is
// after redraw (120) and before that validator, so a slice cannot be
// stuck behind a full-file measure and a paint is not delayed by it.
constexpr int kResponsivePriority = 121;
constexpr std::size_t kDefaultHugeUndoBytes = 8u * 1024u * 1024u;

std::size_t max_open_bytes() {
  return test_max_open_bytes(kDefaultMaxOpenBytes);
}

std::size_t max_open_hard_bytes() {
  return test_max_open_hard_bytes(kDefaultMaxOpenHardBytes);
}

std::string hard_open_limit_phrase(std::size_t hard) {
  const std::size_t mib = 1024u * 1024u;
  if (hard >= mib && hard % mib == 0) {
    return std::to_string(hard / mib) + " MiB";
  }
  return format_bytes(hard);
}

std::string hard_open_refusal(std::size_t hard) {
  return "The file is larger than " + hard_open_limit_phrase(hard) +
         ". It will not be opened.";
}

std::size_t max_paste_bytes() {
  return test_max_paste_bytes(kDefaultMaxPasteBytes);
}

int max_find_hits() {
  return test_max_find_hits(kDefaultMaxFindHits);
}

int find_chunk_size() {
  return test_find_chunk(kDefaultFindChunk);
}

std::size_t huge_undo_limit() {
  return test_huge_undo_bytes(kDefaultHugeUndoBytes);
}

// GtkSourceUndoManagerDefault keeps redo groups to the right of `location`
// and has no public call that drops only those. A Replace All has to drop
// them, or the next redo would revive an edit from before the replace,
// while the undo groups on the left stay so that edit can still be undone.
// The instance layout is GtkSourceUndoManagerDefault in 3.24.11: GObject,
// then the private pointer. The private struct starts with the buffer, the
// action-group queue, and the location list node.
struct UndoManagerPeek {
  GObject parent;
  void* priv;
};

struct UndoPrivPeek {
  void* buffer;
  GQueue* groups;
  GList* location;
};

void discard_gtk_redo(const Glib::RefPtr<Gsv::Buffer>& buf) {
  if (!buf || !buf->can_redo()) {
    return;
  }
  GtkSourceUndoManager* mgr = gtk_source_buffer_get_undo_manager(buf->gobj());
  if (mgr == nullptr) {
    return;
  }
  const char* type_name = G_OBJECT_TYPE_NAME(mgr);
  if (type_name == nullptr ||
      std::strcmp(type_name, "GtkSourceUndoManagerDefault") != 0) {
    return;
  }
  auto* priv = static_cast<UndoPrivPeek*>(
      static_cast<UndoManagerPeek*>(static_cast<void*>(mgr))->priv);
  if (priv == nullptr || priv->groups == nullptr || priv->location == nullptr) {
    return;
  }
  int undo_groups = 0;
  bool saw_location = false;
  for (GList* node = priv->groups->head; node != nullptr; node = node->next) {
    if (node == priv->location) {
      saw_location = true;
      break;
    }
    ++undo_groups;
  }
  if (!saw_location) {
    return;
  }
  const int restore = buf->get_max_undo_levels();
  if (undo_groups <= 0) {
    buf->set_max_undo_levels(0);
  } else {
    // Setting the level equal to the undo count trims redo first. Passing
    // through -1 forces that trim even when the level is already the count.
    buf->set_max_undo_levels(-1);
    buf->set_max_undo_levels(undo_groups);
  }
  buf->set_max_undo_levels(restore == 0 ? 100 : restore);
}

// The ActionGroup that the next undo would replay: the group just left of
// the undo manager's location (the tail when the location is at the end).
// Consecutive single-character typing or Backspace/Delete presses are
// merged into the previous group when the user action ends, so this
// pointer only changes when an edit became its own undo step. Returns
// false when the manager is not the default one and cannot be inspected.
bool next_undo_group(const Glib::RefPtr<Gsv::Buffer>& buf, void*& group) {
  group = nullptr;
  if (!buf) {
    return false;
  }
  GtkSourceUndoManager* mgr = gtk_source_buffer_get_undo_manager(buf->gobj());
  if (mgr == nullptr) {
    return false;
  }
  const char* type_name = G_OBJECT_TYPE_NAME(mgr);
  if (type_name == nullptr ||
      std::strcmp(type_name, "GtkSourceUndoManagerDefault") != 0) {
    return false;
  }
  auto* priv = static_cast<UndoPrivPeek*>(
      static_cast<UndoManagerPeek*>(static_cast<void*>(mgr))->priv);
  if (priv == nullptr || priv->groups == nullptr) {
    return false;
  }
  GList* node = priv->location != nullptr ? priv->location->prev
                                          : priv->groups->tail;
  group = node != nullptr ? node->data : nullptr;
  return true;
}

std::size_t count_newlines(const char* data, std::size_t len) {
  return static_cast<std::size_t>(
      std::count(data, data + len, '\n'));
}

std::size_t count_non_bmp(const char* data, std::size_t len) {
  std::size_t count = 0;
  for (std::size_t i = 0; i < len; ++i) {
    if ((static_cast<unsigned char>(data[i]) & 0xF8u) == 0xF0u) {
      ++count;
    }
  }
  return count;
}

bool has_long_line(const char* data, std::size_t len, std::size_t limit) {
  std::size_t run = 0;
  for (std::size_t i = 0; i < len; ++i) {
    if (data[i] == '\n') {
      run = 0;
    } else if (++run >= limit) {
      return true;
    }
  }
  return false;
}

// Buffer text uses LF. `kinds` is one entry per buffer line: 'n' LF, 'c' CRLF,
// 'r' CR, or 0 when that line has no break. Mixed files keep each line's
// own break instead of restyling the whole buffer.
NewlineStyle normalize_newlines(std::string& raw, std::vector<char>& kinds) {
  kinds.clear();
  std::size_t crlf = 0;
  std::size_t lf = 0;
  std::size_t cr = 0;
  std::string out;
  out.reserve(raw.size());
  std::string cur;
  auto push_line = [&](char kind) {
    out.append(cur);
    kinds.push_back(kind);
    if (kind != 0) {
      out.push_back('\n');
    }
    cur.clear();
  };
  for (std::size_t i = 0; i < raw.size(); ++i) {
    const char c = raw[i];
    if (c == '\r') {
      if (i + 1 < raw.size() && raw[i + 1] == '\n') {
        ++crlf;
        ++i;
        push_line('c');
      } else {
        ++cr;
        push_line('r');
      }
    } else if (c == '\n') {
      ++lf;
      push_line('n');
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) {
    push_line(0);
  }
  raw.swap(out);
  NewlineStyle style = NewlineStyle::Lf;
  if (crlf > 0 && crlf >= lf && crlf >= cr) {
    style = NewlineStyle::Crlf;
  } else if (cr > 0 && cr > lf) {
    style = NewlineStyle::Cr;
  }
  return style;
}

std::string apply_newline_style(const std::string& in, NewlineStyle style) {
  if (style == NewlineStyle::Lf) {
    return in;
  }
  std::string out;
  out.reserve(in.size() + (style == NewlineStyle::Crlf ? in.size() / 8 : 0));
  for (char c : in) {
    if (c == '\n') {
      if (style == NewlineStyle::Crlf) {
        out.push_back('\r');
        out.push_back('\n');
      } else {
        out.push_back('\r');
      }
    } else {
      out.push_back(c);
    }
  }
  return out;
}

bool write_all_fd(int fd, const std::string& bytes, std::string& error,
                  bool inplace_copy) {
  const char* p = bytes.data();
  std::size_t left = bytes.size();
#ifndef LUNDUKE_EDIT_TEST_HOOKS
  (void)inplace_copy;
#endif
  while (left > 0) {
    ssize_t n = 0;
#ifdef LUNDUKE_EDIT_TEST_HOOKS
    if (inplace_copy && MainWindow::test_write_hook_ != nullptr) {
      n = MainWindow::test_write_hook_(fd, p, left, true);
    } else {
      n = ::write(fd, p, left);
    }
#else
    n = ::write(fd, p, left);
#endif
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      error = std::string("Could not write file: ") + std::strerror(errno);
      return false;
    }
    if (n == 0) {
      error = "Could not write file.";
      return false;
    }
    p += n;
    left -= static_cast<std::size_t>(n);
  }
  if (::fsync(fd) != 0) {
    error = std::string("Could not flush file to disk: ") + std::strerror(errno);
    return false;
  }
  return true;
}

struct SavedXattr {
  std::string name;
  std::string value;
};

std::vector<SavedXattr> read_xattrs(int fd) {
  std::vector<SavedXattr> out;
  if (fd < 0) {
    return out;
  }
  ssize_t size = flistxattr(fd, nullptr, 0);
  if (size <= 0 || size > 1024 * 1024) {
    return out;
  }
  std::vector<char> names(static_cast<std::size_t>(size));
  size = flistxattr(fd, names.data(), names.size());
  if (size < 0) {
    return out;
  }
  for (ssize_t i = 0; i < size;) {
    const char* name = names.data() + i;
    const std::size_t nlen = std::strlen(name);
    i += static_cast<ssize_t>(nlen + 1);
    if (nlen == 0) {
      break;
    }
    const ssize_t vlen = fgetxattr(fd, name, nullptr, 0);
    if (vlen < 0 || vlen > 1024 * 1024) {
      continue;
    }
    std::string value(static_cast<std::size_t>(vlen), '\0');
    if (fgetxattr(fd, name, value.data(), value.size()) < 0) {
      continue;
    }
    out.push_back(SavedXattr{name, std::move(value)});
  }
  return out;
}

void write_xattrs(int fd, const std::vector<SavedXattr>& attrs) {
  if (fd < 0) {
    return;
  }
  for (const auto& attr : attrs) {
    if (fsetxattr(fd, attr.name.c_str(), attr.value.data(), attr.value.size(),
                  0) != 0) {
      // security.* often needs a privilege the editor does not have.
    }
  }
}

struct OwnedFd {
  int fd{-1};
  explicit OwnedFd(int f = -1) : fd(f) {}
  ~OwnedFd() {
    if (fd >= 0) {
      ::close(fd);
    }
  }
  OwnedFd(const OwnedFd&) = delete;
  OwnedFd& operator=(const OwnedFd&) = delete;
  OwnedFd(OwnedFd&& other) noexcept : fd(other.fd) { other.fd = -1; }
  int get() const { return fd; }
  int release() {
    const int f = fd;
    fd = -1;
    return f;
  }
};

void fsync_parent_best_effort(int dirfd) {
  if (dirfd < 0) {
    return;
  }
  int rc = 0;
#ifdef LUNDUKE_EDIT_TEST_HOOKS
  if (MainWindow::test_dir_fsync_hook_ != nullptr) {
    rc = MainWindow::test_dir_fsync_hook_(dirfd);
  } else {
    rc = ::fsync(dirfd);
  }
#else
  rc = ::fsync(dirfd);
#endif
  if (rc != 0) {
    const int err = errno;
    // EINVAL and EROFS mean the filesystem has no directory flush.
    // EOPNOTSUPP and ENOSYS are the same kind of "not supported".
    if (err != EINVAL && err != EROFS && err != EOPNOTSUPP && err != ENOSYS) {
      g_warning("Could not flush directory after save: %s", std::strerror(err));
    }
  }
}

int make_temp_file(const std::string& dir, const std::string& base,
                   std::string& out_path, std::string& error) {
  std::string name;
  if (base.size() + 8 > static_cast<std::size_t>(NAME_MAX)) {
    name = ".leXXXXXX";
  } else {
    name = "." + base + ".XXXXXX";
  }
  const std::string pattern = Glib::build_filename(dir, name);
  std::vector<char> tmpl(pattern.begin(), pattern.end());
  tmpl.push_back('\0');
  const int fd = mkstemp(tmpl.data());
  if (fd < 0) {
    error = std::string("Could not write temporary file: ") + std::strerror(errno);
    return -1;
  }
  out_path.assign(tmpl.data());
  return fd;
}

int make_temp_anywhere(std::string& out_path, std::string& error) {
  const std::string pattern =
      Glib::build_filename(Glib::get_tmp_dir(), ".leXXXXXX");
  std::vector<char> tmpl(pattern.begin(), pattern.end());
  tmpl.push_back('\0');
  const int fd = mkstemp(tmpl.data());
  if (fd < 0) {
    error = std::string("Could not write temporary file: ") + std::strerror(errno);
    return -1;
  }
  out_path.assign(tmpl.data());
  return fd;
}

mode_t new_file_mode() {
  const mode_t mask = umask(0);
  umask(mask);
  return static_cast<mode_t>(0666 & ~mask);
}

// Stage the full text, fsync it, then copy into the existing inode. A short
// write can still tear that inode; the error names the temp file and says so.
bool write_in_place_staged(int dirfd, const std::string& dir,
                           const std::string& base, const struct stat& st,
                           const std::string& bytes, std::string& error) {
  std::string tmp_path;
  int tmp = make_temp_file(dir, base, tmp_path, error);
  if (tmp < 0) {
    const int mk_err = errno;
    if (mk_err != EACCES && mk_err != ENAMETOOLONG) {
      return false;
    }
    tmp = make_temp_anywhere(tmp_path, error);
    if (tmp < 0) {
      return false;
    }
  }
  OwnedFd tmpfd(tmp);
  std::string write_error;
  if (!write_all_fd(tmpfd.get(), bytes, write_error, false)) {
    ::unlink(tmp_path.c_str());
    error = write_error;
    return false;
  }

  OwnedFd dest(::openat(dirfd, base.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC));
  if (dest.get() < 0) {
    error = std::string("Could not write file: ") + std::strerror(errno) +
            ". A complete copy was left at " + tmp_path + ".";
    return false;
  }
  struct stat now {};
  if (::fstat(dest.get(), &now) != 0 || !S_ISREG(now.st_mode) ||
      now.st_ino != st.st_ino || now.st_dev != st.st_dev) {
    error = "Could not write file: it changed during save. A complete copy was "
            "left at " +
            tmp_path + ".";
    return false;
  }
  if (!write_all_fd(dest.get(), bytes, write_error, true)) {
    error = "The file may be damaged. A complete copy was left at " + tmp_path +
            ". " + write_error;
    return false;
  }
  if (::ftruncate(dest.get(), static_cast<off_t>(bytes.size())) != 0) {
    error = std::string("The file may be damaged. A complete copy was left at ") +
            tmp_path + ". " + std::strerror(errno);
    return false;
  }
  if (::fsync(dest.get()) != 0) {
    error = std::string("The file may be damaged. A complete copy was left at ") +
            tmp_path + ". " + std::strerror(errno);
    return false;
  }
  ::unlink(tmp_path.c_str());
  return true;
}

bool replace_following(const std::string& path, const std::string& bytes,
                       std::string& error, bool allow_symlink);

bool save_through_symlink(const std::string& path, const std::string& bytes,
                          std::string& error, bool allow_symlink) {
  if (!allow_symlink) {
    error = "Could not replace file: refusing to follow a symlink.";
    return false;
  }
  char* canon = ::realpath(path.c_str(), nullptr);
  if (canon == nullptr) {
    error = std::string("Could not resolve symlink: ") + std::strerror(errno);
    return false;
  }
  const std::string target(canon);
  std::free(canon);
  return replace_following(target, bytes, error, false);
}

// Open the parent, then the final component with O_NOFOLLOW. A symlink is
// resolved once and the target is opened the same way; a symlink there is
// refused. The temp file stays mode 0600 until rename, then the destination
// is chmodded. Directory fsync failure after a successful rename is logged
// and is not a failed save.
bool replace_following(const std::string& path, const std::string& bytes,
                       std::string& error, bool allow_symlink) {
  const std::string dir = Glib::path_get_dirname(path);
  const std::string base = Glib::path_get_basename(path);
  if (base.empty() || base == "." || base == "..") {
    error = "Could not replace file.";
    return false;
  }
  OwnedFd dirfd(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (dirfd.get() < 0) {
    if (errno == ENOENT) {
      error = "The folder for this file does not exist. Create the folder "
              "first, or use Save As to choose another location.\n" + dir;
      return false;
    }
    error = std::string("Could not open directory: ") + std::strerror(errno);
    return false;
  }

  OwnedFd pathfd(
      ::openat(dirfd.get(), base.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
  if (pathfd.get() < 0 && errno == ELOOP) {
    return save_through_symlink(path, bytes, error, allow_symlink);
  }

  struct stat st {};
  bool existed = false;
  if (pathfd.get() >= 0) {
    if (::fstat(pathfd.get(), &st) != 0) {
      error = std::string("Could not stat file: ") + std::strerror(errno);
      return false;
    }
    if (S_ISLNK(st.st_mode)) {
      return save_through_symlink(path, bytes, error, allow_symlink);
    }
    if (!S_ISREG(st.st_mode)) {
      error = "Could not replace file: not a regular file.";
      return false;
    }
    existed = true;
  } else if (errno != ENOENT) {
    error = std::string("Could not open file: ") + std::strerror(errno);
    return false;
  }

  if (existed && ((st.st_mode & 0222) == 0 ||
                  (::access(path.c_str(), W_OK) != 0 && errno == EACCES))) {
    error = "This file is read-only. Change its permissions or use Save As to "
            "save a copy.";
    return false;
  }

  if (existed && st.st_nlink > 1) {
    return write_in_place_staged(dirfd.get(), dir, base, st, bytes, error);
  }

  std::string tmp_path;
  const int tmp = make_temp_file(dir, base, tmp_path, error);
  if (tmp < 0) {
    const int mk_err = errno;
    if (existed && (mk_err == EACCES || mk_err == ENAMETOOLONG)) {
      return write_in_place_staged(dirfd.get(), dir, base, st, bytes, error);
    }
    return false;
  }
  OwnedFd tmpfd(tmp);

  std::vector<SavedXattr> attrs;
  if (existed) {
    if (::fchown(tmpfd.get(), st.st_uid, st.st_gid) != 0) {
      // EPERM is normal when the file is owned by someone else.
    }
    OwnedFd src(::openat(dirfd.get(), base.c_str(),
                         O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    attrs = read_xattrs(src.get());
    write_xattrs(tmpfd.get(), attrs);
  }

  if (!write_all_fd(tmpfd.get(), bytes, error, false)) {
    ::unlink(tmp_path.c_str());
    return false;
  }
  if (::close(tmpfd.release()) != 0) {
    error = std::string("Could not write temporary file: ") + std::strerror(errno);
    ::unlink(tmp_path.c_str());
    return false;
  }

  if (existed) {
    OwnedFd check(::openat(dirfd.get(), base.c_str(),
                           O_PATH | O_NOFOLLOW | O_CLOEXEC));
    struct stat chk {};
    if (check.get() < 0 || ::fstat(check.get(), &chk) != 0 ||
        S_ISLNK(chk.st_mode) || chk.st_ino != st.st_ino ||
        chk.st_dev != st.st_dev) {
      ::unlink(tmp_path.c_str());
      error = "Could not replace file: it changed during save.";
      return false;
    }
  } else {
    OwnedFd check(::openat(dirfd.get(), base.c_str(),
                           O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (check.get() >= 0) {
      struct stat chk {};
      if (::fstat(check.get(), &chk) == 0 && S_ISLNK(chk.st_mode)) {
        ::unlink(tmp_path.c_str());
        error = "Could not replace file: refusing to follow a symlink.";
        return false;
      }
    } else if (errno == ELOOP) {
      ::unlink(tmp_path.c_str());
      error = "Could not replace file: refusing to follow a symlink.";
      return false;
    }
  }

  const std::string tmp_base = Glib::path_get_basename(tmp_path);
  if (::renameat(dirfd.get(), tmp_base.c_str(), dirfd.get(), base.c_str()) !=
      0) {
    error = std::string("Could not replace file: ") + std::strerror(errno);
    ::unlink(tmp_path.c_str());
    return false;
  }

  const mode_t mode =
      existed ? static_cast<mode_t>(st.st_mode & 0777) : new_file_mode();
  OwnedFd dest(
      ::openat(dirfd.get(), base.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC));
  if (dest.get() >= 0) {
    if (::fchmod(dest.get(), mode) != 0) {
      g_warning("Could not restore file mode: %s", std::strerror(errno));
    }
    write_xattrs(dest.get(), attrs);
  }

  // rename already published the new bytes. A directory flush failure must
  // not be reported as a failed save.
  fsync_parent_best_effort(dirfd.get());
  return true;
}

bool replace_file_contents(const std::string& path, const std::string& bytes,
                           std::string& error) {
  return replace_following(path, bytes, error, true);
}

// Secondary text for an open failure: the reason, then the path on its own
// line. errno is captured at the failing call; a later close must not replace it.
std::string open_failure_text(const std::string& path, int err, bool non_regular,
                              bool is_directory) {
  const char* reason = nullptr;
  if (is_directory || err == EISDIR) {
    reason = "That path is a directory";
  } else if (non_regular) {
    reason = "That path is not a regular file";
  } else if (err == EACCES) {
    reason = "Permission denied";
  } else if (err == ENOENT) {
    reason = "No such file";
  } else if (err != 0) {
    reason = std::strerror(err);
  }
  if (reason == nullptr || reason[0] == '\0') {
    return path;
  }
  return std::string(reason) + "\n" + path;
}

bool text_contains_nul(const Glib::ustring& text) {
  return text.bytes() != std::strlen(text.c_str()) ||
         text.find('\0') != Glib::ustring::npos;
}

std::string canonical_path(const std::string& path) {
  if (path.empty()) {
    return path;
  }
  char* canon = ::realpath(path.c_str(), nullptr);
  if (canon == nullptr) {
    return path;
  }
  std::string out(canon);
  std::free(canon);
  return out;
}

Glib::ustring strip_carriage_returns(const Glib::ustring& in) {
  std::string raw(in.data(), in.bytes());
  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\r') {
      if (i + 1 < raw.size() && raw[i + 1] == '\n') {
        continue;
      }
      out.push_back('\n');
    } else {
      out.push_back(raw[i]);
    }
  }
  return Glib::ustring(out);
}

struct LinePart {
  std::string text;
  bool nl{false};
};

std::vector<LinePart> split_lf_lines(const std::string& s) {
  std::vector<LinePart> parts;
  std::size_t i = 0;
  while (i < s.size()) {
    const std::size_t nl = s.find('\n', i);
    if (nl == std::string::npos) {
      parts.push_back(LinePart{s.substr(i), false});
      break;
    }
    parts.push_back(LinePart{s.substr(i, nl - i), true});
    i = nl + 1;
    if (i == s.size()) {
      break;
    }
  }
  return parts;
}

bool is_utf16(const std::string& enc) {
  return enc == "UTF-16LE" || enc == "UTF-16BE";
}

Glib::ustring encoding_label(const std::string& enc) {
  if (enc == "ISO-8859-1") {
    return "Latin-1";
  }
  if (enc == "UTF-16LE") {
    return "UTF-16 LE";
  }
  if (enc == "UTF-16BE") {
    return "UTF-16 BE";
  }
  return enc;
}

// UTF-16 by byte order mark, or for BOM-less text by the pattern of zero
// bytes that ASCII-range characters leave in every other byte.
const char* detect_utf16(const std::string& raw, bool* bom) {
  *bom = false;
  if (raw.size() >= 2) {
    const auto b0 = static_cast<unsigned char>(raw[0]);
    const auto b1 = static_cast<unsigned char>(raw[1]);
    if (b0 == 0xFF && b1 == 0xFE) {
      *bom = true;
      return "UTF-16LE";
    }
    if (b0 == 0xFE && b1 == 0xFF) {
      *bom = true;
      return "UTF-16BE";
    }
  }
  if (raw.size() < 4 || raw.size() % 2 != 0) {
    return nullptr;
  }
  const std::size_t n = std::min<std::size_t>(raw.size(), 65536);
  std::size_t zero_even = 0;
  std::size_t zero_odd = 0;
  for (std::size_t i = 0; i + 1 < n; i += 2) {
    if (raw[i] == '\0') {
      ++zero_even;
    }
    if (raw[i + 1] == '\0') {
      ++zero_odd;
    }
  }
  const std::size_t pairs = n / 2;
  // ASCII-range text in UTF-16 leaves a zero in nearly every high byte.
  // A stray null in a byte file does not.
  const char* guess = nullptr;
  if (pairs >= 2 && zero_odd * 10 >= pairs * 7 && zero_even * 50 <= pairs) {
    guess = "UTF-16LE";
  } else if (pairs >= 2 && zero_even * 10 >= pairs * 7 &&
             zero_odd * 50 <= pairs) {
    guess = "UTF-16BE";
  }
  if (guess == nullptr) {
    return nullptr;
  }
  // The decoded text must look like text: no nulls, no C0 controls other
  // than tab, line feed, form feed and carriage return.
  const bool le = guess[6] == 'L';
  for (std::size_t i = 0; i + 1 < n; i += 2) {
    const unsigned hi = static_cast<unsigned char>(raw[le ? i + 1 : i]);
    const unsigned lo = static_cast<unsigned char>(raw[le ? i : i + 1]);
    if (hi == 0 && lo < 0x20 && lo != '\t' && lo != '\n' && lo != '\r' &&
        lo != '\f') {
      return nullptr;
    }
  }
  return guess;
}

// Splits every line longer than kHugeLineChars into display lines of about
// kVirtualChunk bytes. Each inserted break gets kind 'v' in |kinds|, and
// save writes nothing for it. Breaks go after a space or punctuation when
// one is near, and never inside a multi-byte UTF-8 sequence.
std::size_t insert_virtual_breaks(std::string& text, std::vector<char>& kinds) {
  std::string out;
  out.reserve(text.size() + text.size() / kVirtualChunk + 16);
  std::vector<char> out_kinds;
  out_kinds.reserve(kinds.size() + text.size() / kVirtualChunk + 2);
  std::size_t li = 0;
  std::size_t count = 0;
  std::size_t s = 0;
  while (s <= text.size()) {
    const void* nl = s < text.size()
                         ? std::memchr(text.data() + s, '\n', text.size() - s)
                         : nullptr;
    const std::size_t e =
        nl ? static_cast<std::size_t>(static_cast<const char*>(nl) - text.data())
           : text.size();
    std::size_t pos = s;
    if (e - s > kHugeLineChars) {
      while (e - pos > kVirtualChunk) {
        std::size_t cut = pos + kVirtualChunk;
        std::size_t j = cut;
        bool found = false;
        while (j > pos + kVirtualChunk - 200) {
          const char c = text[j - 1];
          if (c == ' ' || c == ',' || c == ';' || c == '}' || c == '>' ||
              c == '\t') {
            found = true;
            break;
          }
          --j;
        }
        if (found) {
          cut = j;
        } else {
          while (cut > pos + 1 &&
                 (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
            --cut;
          }
        }
        out.append(text, pos, cut - pos);
        out.push_back('\n');
        out_kinds.push_back('v');
        ++count;
        pos = cut;
      }
    }
    out.append(text, pos, e - pos);
    if (!nl) {
      break;
    }
    out.push_back('\n');
    out_kinds.push_back(li < kinds.size() ? kinds[li] : 'n');
    ++li;
    s = e + 1;
  }
  while (li < kinds.size()) {
    out_kinds.push_back(kinds[li++]);
  }
  if (count > 0) {
    text.swap(out);
    kinds.swap(out_kinds);
  }
  return count;
}

char style_kind(NewlineStyle style) {
  if (style == NewlineStyle::Crlf) {
    return 'c';
  }
  if (style == NewlineStyle::Cr) {
    return 'r';
  }
  return 'n';
}

struct SavedLine {
  std::string text;
  char kind{0};
};

std::string apply_line_endings(const std::string& encoded_lf,
                               const std::vector<SavedLine>& source,
                               NewlineStyle style) {
  const auto enc = split_lf_lines(encoded_lf);
  std::string out;
  out.reserve(encoded_lf.size() + encoded_lf.size() / 16);
  for (std::size_t i = 0; i < enc.size(); ++i) {
    out.append(enc[i].text);
    if (!enc[i].nl) {
      continue;
    }
    char kind = style_kind(style);
    if (i < source.size()) {
      kind = source[i].kind == 0 ? style_kind(style) : source[i].kind;
    }
    if (kind == 'v') {
      // Display-only break in a very long line. Not part of the file.
    } else if (kind == 'c') {
      out.append("\r\n");
    } else if (kind == 'r') {
      out.push_back('\r');
    } else {
      out.push_back('\n');
    }
  }
  return out;
}

enum class DiskIdentity { Unchanged, Changed, Missing, Error };

struct DiskCheck {
  DiskIdentity kind{DiskIdentity::Unchanged};
  std::string message;
};

// Compares the path this window loaded with the file that is there now.
// ENOENT is Missing (the buffer may be the only copy). Any other stat
// failure is Error. Both used to look like "unchanged", so a clean close
// dropped the text and a clean save reported success without writing.
DiskCheck file_on_disk(const std::string& path, const std::string& loaded,
                       bool have_id, std::uint64_t dev, std::uint64_t ino,
                       std::int64_t sec, std::int64_t nsec) {
  DiskCheck out;
  if (!have_id || loaded.empty()) {
    return out;
  }
  if (canonical_path(path) != canonical_path(loaded)) {
    return out;
  }
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) {
    if (errno == ENOENT) {
      out.kind = DiskIdentity::Missing;
      out.message = "This file was deleted.";
      return out;
    }
    out.kind = DiskIdentity::Error;
    out.message =
        std::string("Could not read file information: ") + std::strerror(errno);
    return out;
  }
  if (static_cast<std::uint64_t>(st.st_dev) != dev ||
      static_cast<std::uint64_t>(st.st_ino) != ino ||
      static_cast<std::int64_t>(st.st_mtim.tv_sec) != sec ||
      static_cast<std::int64_t>(st.st_mtim.tv_nsec) != nsec) {
    out.kind = DiskIdentity::Changed;
  }
  return out;
}

std::string css_font_family(const std::string& family) {
  std::string out;
  out.reserve(family.size());
  for (const char c : family) {
    if (c == '\\' || c == '"') {
      out.push_back('\\');
    }
    out.push_back(c);
  }
  return out;
}

// GtkTextView reads its layout font from the textview style node. The
// text child is the node that paints the glyphs. Both have to carry the
// face, or a theme rule on one of them wins.
std::string editor_font_css(const Pango::FontDescription& desc) {
  std::string family = desc.get_family();
  if (family.empty()) {
    family = "Monospace";
  }
  double points = 11.0;
  if (desc.get_size() > 0) {
    points = static_cast<double>(desc.get_size()) / Pango::SCALE;
    if (desc.get_size_is_absolute()) {
      points = points * 72.0 / 96.0;
    }
  }
  if (points < 1.0) {
    points = 11.0;
  }
  const int whole = static_cast<int>(std::lround(points));
  return "textview, textview text {\n  font-family: \"" +
         css_font_family(family) + "\";\n  font-size: " +
         std::to_string(whole) + "pt;\n}\n";
}

template <typename Dialog>
int run_modal(Application& app, Dialog& dlg) {
  app.push_reentry();
  const int response = dlg.run();
  app.pop_reentry();
  return response;
}



bool unmodified_insert_key(GdkEventKey* event) {
  if (event == nullptr) {
    return false;
  }
  if (event->keyval != GDK_KEY_Insert && event->keyval != GDK_KEY_KP_Insert) {
    return false;
  }
  const guint mods =
      event->state & gtk_accelerator_get_default_mod_mask();
  return mods == 0;
}

bool insert_release_is_autorepeat(GdkEventKey* event) {
  if (event == nullptr || event->window == nullptr) {
    return false;
  }
  if (!GDK_IS_X11_WINDOW(event->window)) {
    return false;
  }
  Display* display = GDK_WINDOW_XDISPLAY(event->window);
  if (display == nullptr || XEventsQueued(display, QueuedAfterReading) == 0) {
    return false;
  }
  XEvent next;
  XPeekEvent(display, &next);
  return next.type == KeyPress &&
         next.xkey.keycode == event->hardware_keycode &&
         next.xkey.time == event->time;
}

}  // namespace

#ifdef LUNDUKE_EDIT_TEST_HOOKS
ssize_t (*MainWindow::test_write_hook_)(int, const void*, std::size_t,
                                        bool) = nullptr;
int (*MainWindow::test_dir_fsync_hook_)(int) = nullptr;
std::function<void(MainWindow*)> MainWindow::test_during_large_confirm_{};
std::function<const char*(MainWindow*)> MainWindow::test_discard_choice_{};
#endif

std::string MainWindow::ensure_save_as_path(std::string path) {
  // The file chooser already confirmed this path, including overwrite.
  // Rewriting the extension afterward writes a different file than the one
  // the user confirmed (notes.txt.txt must stay notes.txt.txt; "report" must
  // not become report.txt and clobber an existing file).
  return path;
}

bool MainWindow::parse_go_to_line(const std::string& text, int& line) {
  if (text.empty()) {
    return false;
  }
  try {
    std::size_t consumed = 0;
    const int value = std::stoi(text, &consumed);
    if (consumed != text.size()) {
      return false;
    }
    line = value;
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

template <typename Dialog>
int MainWindow::run_window_modal(Dialog& dlg) {
  const auto alive = alive_;
  auto& app = app_;
  ++modal_depth_;
  app.push_reentry();
  const int response = dlg.run();
  if (*alive && modal_depth_ > 0) {
    --modal_depth_;
  }
  app.pop_reentry();
  return response;
}

MainWindow::MainWindow(Application& app) : app_(app) {
  set_title("Untitled — Lunduke Edit");
  set_default_size(640, 420);
  set_border_width(0);
  // Reinforce default icon for WMs that ignore gtk_window_set_default_icon_name.
  set_icon_name(resolve_app_icon_name());

  font_desc_ = Pango::FontDescription(
      app_.font().empty() ? "Monospace 11" : app_.font());
  tab_width_ = app_.tab_width();
  prefer_utf8_ = app_.prefer_utf8();
  open_charset_ = app_.open_charset().empty() ? "UTF-8" : app_.open_charset();
  // A fresh document is UTF-8 even when the next Open uses another charset.
  encoding_ = "UTF-8";
  saved_encoding_ = "UTF-8";
  reset_document_extras();

  doc_buffer_ = Gsv::Buffer::create();
  doc_buffer_->set_max_undo_levels(100);
  save_buffer_ = doc_buffer_;
  text_view_.set_buffer(doc_buffer_);
  auto buf = doc_buffer_;
  find_tag_ = buf->create_tag("lunduke-find-hit");
  find_tag_->property_background() = "#c4d8f0";
  long_hidden_tag_ = buf->create_tag("lunduke-long-line-hide");
  long_hidden_tag_->property_invisible() = true;
  connect_document_signals();

  build_ui();
  build_menus();
  // Before the window is shown the CSS font is what the first layout uses.
  // apply_font also tags the buffer so a later Text → Font still changes
  // the line height after realize, which CSS alone does not.
  apply_font(font_desc_, app_.font_chosen());
  apply_tab_width(tab_width_);

  text_view_.set_wrap_mode(app_.wrap_text() ? Gtk::WRAP_WORD_CHAR
                                            : Gtk::WRAP_NONE);
  text_view_.set_accepts_tab(true);
  text_view_.set_left_margin(4);
  text_view_.set_right_margin(4);
  text_view_.set_top_margin(2);
  text_view_.set_bottom_margin(2);
  text_view_.set_show_line_marks(false);
  text_view_.set_auto_indent(false);
  text_view_.set_highlight_current_line(false);

  text_view_.signal_draw().connect(
      sigc::mem_fun(*this, &MainWindow::on_text_view_draw), false);
  // Before GtkSourceView's binding. Ctrl+Z on the view calls the buffer
  // undo manager directly, which does not know about a Replace All swap.
  // Returning TRUE stops that class handler, so a swap is not followed
  // by an undo of whatever edit is on the buffer just restored.
  g_signal_connect(
      text_view_.gobj(), "key-press-event",
      G_CALLBACK(+[](GtkWidget*, GdkEventKey* event, gpointer data) -> gboolean {
        auto* self = static_cast<MainWindow*>(data);
        if (event == nullptr) {
          return FALSE;
        }
        const guint mods = event->state & gtk_accelerator_get_default_mod_mask();
        const bool ctrl = (mods & GDK_CONTROL_MASK) != 0;
        const bool shift = (mods & GDK_SHIFT_MASK) != 0;
        const bool extra = (mods & (GDK_MOD1_MASK | GDK_SUPER_MASK)) != 0;
        if (!ctrl || extra) {
          return FALSE;
        }
        const bool z = event->keyval == GDK_KEY_z || event->keyval == GDK_KEY_Z;
        const bool y = event->keyval == GDK_KEY_y || event->keyval == GDK_KEY_Y;
        if (!shift && z) {
          self->on_undo();
          return TRUE;
        }
        if ((shift && z) || (!shift && y)) {
          self->on_redo();
          return TRUE;
        }
        return FALSE;
      }),
      this);
  // A resize does not run GTK's first-validate idle again. Measure the
  // new height here, before the expose that follows size-allocate.
  text_view_.signal_size_allocate().connect_notify(
      [this](Gtk::Allocation&) { prevalidate_viewport(); });
  // Undo/redo menu sensitivity must track GtkSourceView undo-manager state.
  // signal_changed() alone is unreliable (keyboard undo via View bindings,
  // and can-undo often notifies after changed). Use property notify + menu map.
  // The document starts as UTF-8. Only the "open next file" radios follow
  // the inherited charset, so a new window does not claim to be Latin-1.
  seeding_ = true;
  sync_encoding_radios();
  if (!prefer_utf8_ && open_latin1_item_) {
    open_latin1_item_->set_active(true);
  } else if (open_utf8_item_) {
    open_utf8_item_->set_active(true);
  }
  seeding_ = false;
  encoding_ = "UTF-8";
  saved_encoding_ = "UTF-8";
  reset_document_extras();

  property_is_active().signal_changed().connect([this]() {
    if (get_visible() && is_active()) {
      app_.note_window_focus(this);
    }
  });

  void (*copy_cb)(GtkTextView*, gpointer) =
      [](GtkTextView* view, gpointer user) {
        static_cast<MainWindow*>(user)->handle_copy_clipboard(view);
      };
  g_signal_connect(text_view_.gobj(), "copy-clipboard", G_CALLBACK(copy_cb),
                   this);
  void (*cut_cb)(GtkTextView*, gpointer) =
      [](GtkTextView* view, gpointer user) {
        static_cast<MainWindow*>(user)->handle_cut_clipboard(view);
      };
  g_signal_connect(text_view_.gobj(), "cut-clipboard", G_CALLBACK(cut_cb),
                   this);
  void (*paste_cb)(GtkTextView*, gpointer) =
      [](GtkTextView* view, gpointer user) {
        static_cast<MainWindow*>(user)->handle_paste_clipboard(view);
      };
  g_signal_connect(text_view_.gobj(), "paste-clipboard", G_CALLBACK(paste_cb),
                   this);
  void (*drag_get_cb)(GtkWidget*, GdkDragContext*, GtkSelectionData*, guint,
                      guint, gpointer) =
      [](GtkWidget* widget, GdkDragContext* context,
         GtkSelectionData* selection_data, guint info, guint time,
         gpointer user) {
        static_cast<MainWindow*>(user)->handle_drag_data_get(
            widget, context, selection_data, info, time);
      };
  g_object_set_data(G_OBJECT(text_view_.gobj()), "lunduke-main-window", this);
  g_signal_connect(text_view_.gobj(), "drag-data-get", G_CALLBACK(drag_get_cb),
                   this);
  text_view_.signal_key_press_event().connect(
      sigc::mem_fun(*this, &MainWindow::on_text_view_key_press), false);
  text_view_.signal_realize().connect([this]() { sync_primary_selection(); },
                                      true);
  text_view_.property_buffer().signal_changed().connect(
      [this]() { sync_primary_selection(); });
  text_view_.signal_button_press_event().connect(
      sigc::mem_fun(*this, &MainWindow::on_text_button_press), false);
  text_view_.signal_button_release_event().connect(
      sigc::mem_fun(*this, &MainWindow::on_text_button_release), false);
  text_view_.signal_drag_data_received().connect(
      sigc::mem_fun(*this, &MainWindow::on_drag_data_received), false);
  // File drops reuse File → Open. Text drags keep the view's own targets.
  // Realize can replace the view's target list, so add the URI target again
  // once the widget is mapped.
  text_view_.drag_dest_add_uri_targets();
  text_view_.signal_map().connect([this]() {
    text_view_.drag_dest_add_uri_targets();
  });
  drag_dest_set(Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
  drag_dest_add_uri_targets();
  signal_drag_data_received().connect(
      sigc::mem_fun(*this, &MainWindow::on_window_drag_data_received), false);
  text_view_.property_overwrite().signal_changed().connect(
      sigc::mem_fun(*this, &MainWindow::sync_overwrite_status));

  show_all_children();
  status_find_frame_.hide();
  update_status();
  update_undo_redo_sensitivity();
  rebuild_recents_menu();

#ifdef LUNDUKE_EDIT_TEST_HOOKS
  // Command-line open test: report the real map, the status text, and
  // whether the busy cursor is on the window. Production builds omit this.
  if (g_getenv("LUNDUKE_EDIT_TEST_ARGV_CHILD") != nullptr) {
    signal_map().connect([this]() {
      unsigned long xid = 0;
      int watch = 0;
      int viewable = 0;
      if (auto win = get_window()) {
        xid = static_cast<unsigned long>(gdk_x11_window_get_xid(win->gobj()));
        viewable = gdk_window_is_viewable(win->gobj()) ? 1 : 0;
        auto cursor = win->get_cursor();
        if (cursor && cursor->get_cursor_type() == Gdk::WATCH) {
          watch = 1;
        }
      }
      if (!watch) {
        if (auto twin = text_view_.get_window(Gtk::TEXT_WINDOW_TEXT)) {
          auto cursor = twin->get_cursor();
          if (cursor && cursor->get_cursor_type() == Gdk::WATCH) {
            watch = 1;
          }
        }
      }
      // watch and viewable before status: the status text contains spaces.
      g_print("ARGV_MAPPED xid=%lu watch=%d viewable=%d status=%s\n", xid,
              watch, viewable, status_find_.get_text().c_str());
      fflush(stdout);
    });
  }
#endif
}

struct MainWindow::LoadState {
  MainWindow* window{nullptr};
  Glib::RefPtr<Gio::Cancellable> cancellable;
  Glib::RefPtr<Gio::File> file;
  Glib::RefPtr<Gio::FileInputStream> stream;
  std::string path;
  std::string raw;
  std::size_t max_bytes{0};
  std::size_t hard_bytes{0};
  bool allow_grow{false};
  bool cancel{false};
  bool close_after{false};
  bool success{false};
  bool active{false};
  bool mutated{false};
  bool undo_open{false};
  enum class Phase { Read, Insert };
  Phase phase{Phase::Read};
  bool decoded{false};
  bool inserted{false};
  bool revealed{false};
  std::size_t file_size{0};
  int progress{0};
  Glib::ustring text;
  std::vector<char> kinds;
  NewlineStyle newlines{NewlineStyle::Lf};
  std::string encoding{"UTF-8"};
  std::string original;
  bool long_line{false};
  int insert_at{0};
  int expected_chars{0};
  bool original_copied{false};
  bool has_cr{false};
  bool saw_nul{false};
  bool saw_long{false};
  bool saw_huge{false};
  bool chunk_done{false};
  std::size_t virtual_breaks{0};
  std::string forced_encoding;
  bool utf16{false};
  bool bom{false};
  bool latin1_fallback{false};
  bool replaced_invalid{false};
  long long invalid_offset{-1};
  bool norm_done{false};
  std::size_t norm_at{0};
  std::string norm_out;
  std::string norm_cur;
  std::size_t norm_crlf{0};
  std::size_t norm_lf{0};
  std::size_t norm_cr{0};
  std::size_t norm_run{0};
  bool text_ready{false};
  std::size_t insert_byte{0};
  bool insert_started{false};
  bool insert_cleared{false};
  int tag_at{0};
  bool tagged{false};
  std::size_t lines_at{0};
  bool lines_ready{false};
  bool draining{false};
  Glib::ustring previous_text;
  bool previous_modified{false};
  std::string previous_encoding;
  NewlineStyle previous_newlines{NewlineStyle::Lf};
  sigc::connection idle;
  std::string base_name;
  int generation{0};
};

MainWindow::~MainWindow() {
  if (gutter_) {
    gutter_->set_logical_line_callbacks({}, {}, {});
  }
  g_object_set_data(G_OBJECT(text_view_.gobj()), "lunduke-main-window", nullptr);
  release_primary_clipboard();
  restore_primary_clipboard_for_view();
  if (alive_) {
    *alive_ = false;
  }
  // Reattach without refreshing the gutter. Child widgets are still
  // alive here; a layout pass during teardown is not.
  if (view_parked_ && doc_buffer_) {
    text_view_.set_buffer(doc_buffer_);
    view_parked_ = false;
  }
  if (load_) {
    load_->window = nullptr;
    load_->cancel = true;
    load_->active = false;
    if (load_->cancellable) {
      load_->cancellable->cancel();
    }
    load_->idle.disconnect();
  }
  loading_ = false;
  find_idle_.disconnect();
  caret_reveal_idle_.disconnect();
  source_feature_idle_.disconnect();
  discard_commit_swap();
  disconnect_document_signals();
  end_find_user_action();
}

void MainWindow::disconnect_document_signals() {
  for (auto& conn : doc_conns_) {
    conn.disconnect();
  }
  doc_conns_.clear();
}

void MainWindow::release_document_marks() {
  sel_only_start_mark_.reset();
  sel_only_end_mark_.reset();
  sel_only_range_valid_ = false;
  extend_anchor_mark_.reset();
  extend_anchor_valid_ = false;
  last_match_start_.reset();
  last_match_end_.reset();
  last_match_valid_ = false;
}

void MainWindow::connect_document_signals() {
  auto buf = doc_buffer_;
  if (!buf) {
    return;
  }
  disconnect_document_signals();
  ending_last_group_known_ = next_undo_group(buf, ending_last_group_);
  ending_action_snapshot_ = false;
  ending_pre_snapshot_ = false;
  ending_outside_snapshot_ = false;
  // gtkmm's connect() defaults to after=true. insert-text and delete-range
  // run their default handlers first in that case, so "changed" updates the
  // status before the cache moves and delete-range has already removed the
  // text we need to measure. Run these before the default handlers.
  doc_conns_.push_back(buf->signal_insert().connect(
      sigc::mem_fun(*this, &MainWindow::on_text_inserted), false));
  doc_conns_.push_back(buf->signal_insert().connect(
      sigc::mem_fun(*this, &MainWindow::on_font_tag_inserted), true));
  doc_conns_.push_back(buf->signal_erase().connect(
      sigc::mem_fun(*this, &MainWindow::on_text_erased), false));
  doc_conns_.push_back(buf->signal_changed().connect(
      sigc::mem_fun(*this, &MainWindow::on_buffer_changed)));
  doc_conns_.push_back(buf->signal_modified_changed().connect(
      sigc::mem_fun(*this, &MainWindow::on_modified_changed)));
  doc_conns_.push_back(buf->signal_mark_set().connect(
      sigc::mem_fun(*this, &MainWindow::on_cursor_moved)));
  // Insert and delete move the cursor without mark-set. The property
  // notifies for those, and for undo, paste, and Replace.
  doc_conns_.push_back(buf->property_cursor_position().signal_changed().connect(
      [this]() {
        if (!seeding_) {
          update_cursor_status();
        }
      }));
  doc_conns_.push_back(buf->property_can_undo().signal_changed().connect(
      sigc::mem_fun(*this, &MainWindow::update_undo_redo_sensitivity)));
  doc_conns_.push_back(buf->property_can_redo().signal_changed().connect(
      sigc::mem_fun(*this, &MainWindow::update_undo_redo_sensitivity)));
  doc_conns_.push_back(buf->signal_begin_user_action().connect([this]() {
    in_user_action_ = true;
    ending_snapshotted_ = false;
    // Remember the undo step that a coalesced edit would merge into.
    ending_group_known_ = next_undo_group(buffer(), ending_group_at_begin_);
    // A snapshot taken just before this action (bulk replace) belongs to it.
    if (ending_pre_snapshot_ || ending_outside_snapshot_) {
      ending_action_snapshot_ = true;
    }
    ending_pre_snapshot_ = false;
    ending_outside_snapshot_ = false;
    // A new edit drops redo, including a Replace All that was undone.
    // Undo and redo themselves open a user action to replay text; that
    // must not throw away the step they are about to walk back to.
    if (!history_replay_ && !seeding_) {
      drop_redo_generations();
    }
  }));
  // After the undo manager has merged or appended this action's group.
  doc_conns_.push_back(buf->signal_end_user_action().connect(
      [this]() { settle_ending_snapshot(); }, true));
  doc_conns_.push_back(buf->signal_end_user_action().connect([this]() {
    in_user_action_ = false;
    ending_snapshotted_ = false;
  }));
  // Before the default handler mutates the buffer, remember which ending
  // snapshot undo/redo should restore. After it, install that snapshot.
  // Live insert/erase tracking is skipped while ending_restore_ is set.
  doc_conns_.push_back(buf->signal_undo().connect(
      [this]() {
        if (!buffer() || !buffer()->can_undo() || source_lines_.empty() ||
            ending_undo_.empty()) {
          return;
        }
        ending_restore_ = true;
        ending_redo_.push_back(ending_kinds());
        pending_kinds_ = ending_undo_.back();
        ending_undo_.pop_back();
        have_pending_kinds_ = true;
      },
      false));
  doc_conns_.push_back(buf->signal_undo().connect(
      [this]() {
        if (!ending_restore_) {
          return;
        }
        if (have_pending_kinds_) {
          apply_ending_kinds(pending_kinds_);
          have_pending_kinds_ = false;
        }
        ending_restore_ = false;
        if (auto live = buffer()) {
          if (!source_lines_.empty() &&
              static_cast<int>(source_lines_.size()) != live->get_line_count()) {
            source_lines_.clear();
            clear_ending_history();
          }
        }
      },
      true));
  doc_conns_.push_back(buf->signal_redo().connect(
      [this]() {
        if (!buffer() || !buffer()->can_redo() || source_lines_.empty() ||
            ending_redo_.empty()) {
          return;
        }
        ending_restore_ = true;
        ending_undo_.push_back(ending_kinds());
        pending_kinds_ = ending_redo_.back();
        ending_redo_.pop_back();
        have_pending_kinds_ = true;
      },
      false));
  doc_conns_.push_back(buf->signal_redo().connect(
      [this]() {
        if (!ending_restore_) {
          return;
        }
        if (have_pending_kinds_) {
          apply_ending_kinds(pending_kinds_);
          have_pending_kinds_ = false;
        }
        ending_restore_ = false;
        if (auto live = buffer()) {
          if (!source_lines_.empty() &&
              static_cast<int>(source_lines_.size()) != live->get_line_count()) {
            source_lines_.clear();
            clear_ending_history();
          }
        }
      },
      true));
}

void MainWindow::adopt_document_buffer(const Glib::RefPtr<Gsv::Buffer>& neu) {
  if (!neu || neu == doc_buffer_) {
    return;
  }
  disconnect_document_signals();
  release_document_marks();
  find_tag_.reset();
  long_hidden_tag_.reset();
  font_tag_.reset();
  doc_buffer_ = neu;
  if (!view_parked_) {
    release_primary_clipboard();
    restore_primary_clipboard_for_view();
    text_view_.set_buffer(doc_buffer_);
  }
  auto table = doc_buffer_->get_tag_table();
  auto take = [&](const char* name) {
    if (!table) {
      return Glib::RefPtr<Gtk::TextTag>();
    }
    return table->lookup(name);
  };
  find_tag_ = take("lunduke-find-hit");
  if (!find_tag_) {
    find_tag_ = doc_buffer_->create_tag("lunduke-find-hit");
    find_tag_->property_background() = "#c4d8f0";
  }
  long_hidden_tag_ = take("lunduke-long-line-hide");
  if (!long_hidden_tag_) {
    long_hidden_tag_ = doc_buffer_->create_tag("lunduke-long-line-hide");
    long_hidden_tag_->property_invisible() = true;
  }
  font_tag_ = take("lunduke-editor-font");
  if (!font_tag_) {
    font_tag_ = doc_buffer_->create_tag("lunduke-editor-font");
    font_tag_->property_font_desc() = font_desc_;
  }
  connect_document_signals();
}

void MainWindow::suspend_source_features() {
  if (!doc_buffer_ || source_features_suspended_) {
    return;
  }
  saved_highlight_syntax_ = doc_buffer_->get_highlight_syntax();
  saved_highlight_brackets_ = doc_buffer_->get_highlight_matching_brackets();
  doc_buffer_->set_highlight_syntax(false);
  doc_buffer_->set_highlight_matching_brackets(false);
  if (find_highlights_on_) {
    clear_find_highlights();
    find_highlights_on_ = false;
  }
  source_features_suspended_ = true;
}

void MainWindow::restore_source_features() {
  source_feature_idle_.disconnect();
  if (doc_buffer_) {
    doc_buffer_->set_highlight_syntax(saved_highlight_syntax_);
    doc_buffer_->set_highlight_matching_brackets(saved_highlight_brackets_);
  }
  source_features_suspended_ = false;
}

void MainWindow::discard_commit_swap() {
  if (commit_swap_buffer_ && commit_swap_undo_open_) {
    try {
      commit_swap_buffer_->end_not_undoable_action();
    } catch (...) {
    }
  }
  commit_swap_undo_open_ = false;
  commit_swap_font_.reset();
  commit_swap_buffer_.reset();
}

bool MainWindow::insert_commit_piece(const Glib::ustring& piece) {
  if (!commit_swap_buffer_ || piece.empty()) {
    return true;
  }
  const char* data = piece.data();
  const std::size_t bytes = piece.bytes();
  for (std::size_t i = 0; i < bytes; ++i) {
    if (data[i] == '\n') {
      find_scan_.commit_run = 0;
    } else if (++find_scan_.commit_run >=
               static_cast<std::size_t>(kLongLineChars)) {
      find_scan_.commit_saw_long = true;
    }
  }
  try {
    commit_swap_buffer_->insert(commit_swap_buffer_->end(), piece);
  } catch (const std::bad_alloc&) {
    return false;
  }
  if (commit_swap_font_) {
    const bool modified = commit_swap_buffer_->get_modified();
    auto end = commit_swap_buffer_->end();
    auto start = end;
    if (start.backward_chars(static_cast<int>(piece.length()))) {
      commit_swap_buffer_->apply_tag(commit_swap_font_, start, end);
    }
    if (commit_swap_buffer_->get_modified() != modified) {
      commit_swap_buffer_->set_modified(modified);
    }
  }
  return true;
}

Glib::RefPtr<Gsv::Buffer> MainWindow::buffer() {
  if (doc_buffer_) {
    return doc_buffer_;
  }
  return Glib::RefPtr<Gsv::Buffer>::cast_static(text_view_.get_buffer());
}

void MainWindow::park_document_view() {
  if (view_parked_ || !doc_buffer_) {
    return;
  }
  if (!scratch_buffer_) {
    // A plain TextBuffer makes GtkSourceView assert on the style scheme
    // for every paint while the document is parked.
    scratch_buffer_ = Gsv::Buffer::create();
    scratch_buffer_->set_max_undo_levels(0);
  } else if (scratch_buffer_->get_char_count() != 0) {
    scratch_buffer_->set_text("");
  }
  release_primary_clipboard();
  restore_primary_clipboard_for_view();
  text_view_.set_buffer(scratch_buffer_);
  view_parked_ = true;
}

void MainWindow::unpark_document_view() {
  if (!view_parked_) {
    return;
  }
  const int lines = doc_buffer_ ? doc_buffer_->get_line_count() : 0;
  // Arm before set_buffer. Attaching can expose synchronously, and that
  // paint has to measure the screen before it walks lines.
  if (lines > 400) {
    layout_guard_ = true;
  }
  if (doc_buffer_) {
    restore_primary_clipboard_for_view();
    text_view_.set_buffer(doc_buffer_);
  }
  view_parked_ = false;
  if (doc_buffer_) {
    auto iter = doc_buffer_->get_iter_at_mark(doc_buffer_->get_insert());
    if (iter.is_start()) {
      if (auto vadj = text_view_.get_vadjustment()) {
        vadj->set_value(0);
      }
    }
  }
  if (layout_guard_) {
    prevalidate_viewport();
  }
  if (gutter_) {
    gutter_->follow_view_adjustment();
    gutter_->refresh();
  }
}

void MainWindow::prevalidate_viewport() {
  if (validating_layout_) {
    return;
  }
  auto buf = text_view_.get_buffer();
  if (!buf || buf->begin() == buf->end()) {
    validated_through_px_ = 0;
    return;
  }
  GtkTextLayout* layout = text_view_layout(text_view_);
  if (layout == nullptr) {
    return;
  }
  if (gtk_text_layout_is_valid(layout)) {
    validated_through_px_ = 1 << 28;
    return;
  }
  // get_line_at_y clamps to the height measured so far, so a line that
  // still has no height is reported as the last measured one. That made
  // a window grown past the first allocation skip validation and walk
  // every remaining line. The first line's own height is the reset.
  int top_y = 0;
  int top_height = 0;
  text_view_.get_line_yrange(buf->begin(), top_y, top_height);
  if (top_height <= 0) {
    validated_through_px_ = 0;
  }
  Gdk::Rectangle vis;
  text_view_.get_visible_rect(vis);
  const int allocated = text_view_.get_allocated_height();
  int screen = std::max(vis.get_height(), allocated);
  if (screen < 64) {
    screen = 480;
  }
  // gtk_text_view_size_allocate sets the pixel-cache extra to half the
  // allocation. The expose clip is about that much taller than the
  // window, and one unmeasured line makes get_lines walk the buffer.
  const int extra = screen / 2;
  const int slack = 512;
  const int need =
      std::max(0, vis.get_y()) + screen + extra + slack;
  if (validated_through_px_ >= need) {
    return;
  }
  int budget = need - validated_through_px_;
  // A single call stays on the order of a tall screen. The cap is only
  // a guard; the need above is what the following paint will touch.
  if (budget > 16384) {
    budget = 16384;
  }
  validating_layout_ = true;
  gtk_text_layout_validate(layout, budget);
  validating_layout_ = false;
  if (gtk_text_layout_is_valid(layout) ||
      validated_through_px_ > (1 << 28) - budget) {
    validated_through_px_ = 1 << 28;
  } else {
    validated_through_px_ += budget;
  }
}

bool MainWindow::on_text_view_draw(const Cairo::RefPtr<Cairo::Context>&) {
  // Before GtkSourceView's draw. One bounded validate stores heights on
  // the visible lines so that draw stops at the clip instead of walking
  // a million zero-height lines.
  prevalidate_viewport();
  layout_guard_ = false;
  return false;
}

bool MainWindow::layout_gap_before(int line, int& last_good_line) {
  auto buf = text_view_.get_buffer();
  if (!buf) {
    return false;
  }
  const int lines = buf->get_line_count();
  if (lines < 800 || line < 2) {
    return false;
  }
  const int capped = std::min(line, lines - 1);
  auto height_at = [&](int at) {
    int y = 0;
    int height = 0;
    text_view_.get_line_yrange(buf->get_iter_at_line(std::max(0, at)), y,
                               height);
    return height;
  };
  if (height_at(capped / 2) > 0 && height_at(capped) > 0) {
    return false;
  }
  int lo = 0;
  int hi = capped;
  while (lo + 1 < hi) {
    const int mid = lo + (hi - lo) / 2;
    if (height_at(mid) > 0) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  last_good_line = lo;
  return height_at(std::min(lo + 1, capped)) <= 0;
}

void MainWindow::on_scroll_value_changed() {
  if (adjusting_scroll_ || view_parked_ || loading_ || seeding_) {
    return;
  }
  auto buf = text_view_.get_buffer();
  auto vadj = text_view_.get_vadjustment();
  if (!buf || !vadj) {
    return;
  }
  int last_good = 0;
  if (!layout_gap_before(buf->get_line_count() - 1, last_good)) {
    return;
  }
  int y = 0;
  int height = 0;
  text_view_.get_line_yrange(buf->get_iter_at_line(last_good), y, height);
  const double page = vadj->get_page_size();
  double max_safe = static_cast<double>(y + std::max(height, 0)) - page;
  if (max_safe < 0) {
    max_safe = 0;
  }
  if (vadj->get_value() > max_safe + 2.0) {
    adjusting_scroll_ = true;
    vadj->set_value(max_safe);
    adjusting_scroll_ = false;
    note_caret_for_reveal();
  }
}

void MainWindow::note_caret_for_reveal() {
  if (adjusting_scroll_ || view_parked_ || loading_ || seeding_) {
    return;
  }
  follow_caret_ = true;
  follow_caret_spins_ = 0;
  follow_line_ = 0;
  follow_caret_upper_ = -1;
  if (!caret_reveal_idle_.connected()) {
    caret_reveal_idle_ = Glib::signal_timeout().connect(
        sigc::mem_fun(*this, &MainWindow::reveal_caret_idle), 15,
        kResponsivePriority);
  }
}

bool MainWindow::caret_line_visible() {
  auto buf = text_view_.get_buffer();
  if (!buf) {
    return false;
  }
  auto caret = buf->get_iter_at_mark(buf->get_insert());
  int y = 0;
  int height = 0;
  text_view_.get_line_yrange(caret, y, height);
  if (height <= 0) {
    return false;
  }
  // Unmeasured lines report a height of 0, so the caret's y collapses
  // into the top of the buffer and looks on-screen. A line halfway to
  // the caret has to have a real height before this y means anything.
  const int caret_line = caret.get_line();
  if (caret_line > 400) {
    int mid_y = 0;
    int mid_h = 0;
    text_view_.get_line_yrange(buf->get_iter_at_line(caret_line / 2), mid_y,
                               mid_h);
    if (mid_h <= 0) {
      return false;
    }
  }
  Gdk::Rectangle vis;
  text_view_.get_visible_rect(vis);
  Gtk::TextIter top_iter;
  int top_line_y = 0;
  text_view_.get_line_at_y(top_iter, std::max(vis.get_y(), 0), top_line_y);
  // Pixel y can still sit inside the top screen while the caret is
  // hundreds of thousands of lines below. Trust the line numbers.
  if (caret_line > top_iter.get_line() + 120) {
    return false;
  }
  const int top = vis.get_y();
  const int bottom = top + vis.get_height();
  return y < bottom && (y + height) > top;
}

bool MainWindow::reveal_caret_idle() {
  if (!follow_caret_ || view_parked_ || loading_ || seeding_) {
    follow_caret_ = false;
    return false;
  }
  auto buf = text_view_.get_buffer();
  if (!buf || buf->begin() == buf->end()) {
    follow_caret_ = false;
    return false;
  }
  if (++follow_caret_spins_ > 20000) {
    follow_caret_ = false;
    return false;
  }
  const int caret_line =
      buf->get_iter_at_mark(buf->get_insert()).get_line();
  const int last_line = std::max(0, buf->get_line_count() - 1);
  const int goal = std::min(caret_line, last_line);
  // get_iter_location only fills GTK's one-line display cache. The stored
  // line height stays 0, the caret's y collapses into the top screen, and
  // a scroll lands tens of thousands of lines short. validate() writes the
  // height onto the line, which is what a later scroll needs.
  if (GtkTextLayout* layout = text_view_layout(text_view_)) {
    if (!gtk_text_layout_is_valid(layout)) {
      const gint64 t0 = g_get_monotonic_time();
      do {
        gtk_text_layout_validate(layout, 4000);
      } while (!gtk_text_layout_is_valid(layout) &&
               g_get_monotonic_time() - t0 < 25000);
    }
  }
  int measured_through = 0;
  const bool caught_up = !layout_gap_before(goal, measured_through);
  auto vadj = text_view_.get_vadjustment();
  const double upper = vadj ? vadj->get_upper() : 0;
  if (caught_up && vadj && !caret_line_visible()) {
    GtkTextView* tv = GTK_TEXT_VIEW(text_view_.gobj());
    GtkTextLayout* layout = text_view_layout(text_view_);
    if (layout != nullptr && gtk_text_layout_is_valid(layout)) {
      // Layout is complete, so this scrolls with real coordinates
      // instead of queueing a pending scroll against a collapsed y.
      adjusting_scroll_ = true;
      gtk_text_view_scroll_mark_onscreen(
          tv, gtk_text_buffer_get_insert(GTK_TEXT_BUFFER(buf->gobj())));
      adjusting_scroll_ = false;
    } else {
      auto caret = buf->get_iter_at_mark(buf->get_insert());
      int y = 0;
      int height = 0;
      text_view_.get_line_yrange(caret, y, height);
      const double page = vadj->get_page_size();
      double target = static_cast<double>(y + std::max(height, 0)) - page;
      if (target < vadj->get_lower()) {
        target = vadj->get_lower();
      }
      const double max_value =
          std::max(vadj->get_lower(), vadj->get_upper() - page);
      if (target > max_value) {
        target = max_value;
      }
      adjusting_scroll_ = true;
      vadj->set_value(target);
      adjusting_scroll_ = false;
    }
  }
  const bool stable = follow_caret_upper_ >= 0 &&
                      std::abs(upper - follow_caret_upper_) < 1.0;
  follow_caret_upper_ = vadj ? vadj->get_upper() : upper;
  if (caught_up && caret_line_visible() && stable) {
    follow_caret_ = false;
    return false;
  }
  return true;
}

void MainWindow::build_ui() {
  add(root_);
  root_.pack_start(menubar_, Gtk::PACK_SHRINK);

  info_label_.set_line_wrap(true);
  info_label_.set_xalign(0.0f);
  info_label_.set_width_chars(40);
  info_label_.set_max_width_chars(90);
  info_label_.set_hexpand(true);
  if (auto* content = dynamic_cast<Gtk::Container*>(info_bar_.get_content_area())) {
    content->add(info_label_);
  }
  info_bar_.set_show_close_button(true);
  if (auto* actions = dynamic_cast<Gtk::ButtonBox*>(info_bar_.get_action_area())) {
    actions->set_layout(Gtk::BUTTONBOX_END);
    actions->set_homogeneous(false);
  }
  info_bar_.signal_response().connect(
      sigc::mem_fun(*this, &MainWindow::on_info_response));
  info_bar_.set_no_show_all(true);
  info_label_.show();
  root_.pack_start(info_bar_, Gtk::PACK_SHRINK);

  gutter_ = Gtk::manage(new LineGutter(text_view_));
  gutter_->set_logical_line_callbacks(
      [this](int buf_line) { return logical_line_for_buffer_line(buf_line); },
      [this](int buf_line) { return is_virtual_continuation(buf_line); },
      [this]() { return logical_line_count(); });
  editor_row_.pack_start(*gutter_, Gtk::PACK_SHRINK);

  scrolled_.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
  scrolled_.add(text_view_);
  // Packing into the scrolled window replaces the text view's vadjustment.
  // Rebind the gutter to the adjustment that actually scrolls.
  gutter_->follow_view_adjustment();
  if (auto vadj = text_view_.get_vadjustment()) {
    vadj->signal_value_changed().connect(
        sigc::mem_fun(*this, &MainWindow::on_scroll_value_changed));
  }
  editor_row_.pack_start(scrolled_, Gtk::PACK_EXPAND_WIDGET);
  root_.pack_start(editor_row_, Gtk::PACK_EXPAND_WIDGET);

  status_box_.set_border_width(2);
  status_box_.set_spacing(2);

  status_pos_frame_.set_shadow_type(Gtk::SHADOW_IN);
  status_mode_frame_.set_shadow_type(Gtk::SHADOW_IN);
  status_enc_frame_.set_shadow_type(Gtk::SHADOW_IN);
  status_find_frame_.set_shadow_type(Gtk::SHADOW_IN);
  status_bytes_frame_.set_shadow_type(Gtk::SHADOW_IN);

  status_pos_.set_halign(Gtk::ALIGN_START);
  status_pos_.set_margin_start(6);
  status_pos_.set_margin_end(6);
  status_pos_.set_margin_top(2);
  status_pos_.set_margin_bottom(2);

  status_mode_.set_halign(Gtk::ALIGN_CENTER);
  status_mode_.set_margin_start(10);
  status_mode_.set_margin_end(10);
  status_mode_.set_margin_top(2);
  status_mode_.set_margin_bottom(2);

  status_enc_.set_halign(Gtk::ALIGN_CENTER);
  status_enc_.set_margin_start(8);
  status_enc_.set_margin_end(8);
  status_enc_.set_margin_top(2);
  status_enc_.set_margin_bottom(2);

  status_find_.set_halign(Gtk::ALIGN_CENTER);
  status_find_.set_margin_start(8);
  status_find_.set_margin_end(8);
  status_find_.set_margin_top(2);
  status_find_.set_margin_bottom(2);

  status_bytes_.set_halign(Gtk::ALIGN_END);
  status_bytes_.set_margin_start(6);
  status_bytes_.set_margin_end(6);
  status_bytes_.set_margin_top(2);
  status_bytes_.set_margin_bottom(2);

  status_pos_frame_.add(status_pos_);
  status_mode_frame_.add(status_mode_);
  status_enc_frame_.add(status_enc_);
  status_find_frame_.add(status_find_);
  status_bytes_frame_.add(status_bytes_);

  status_box_.pack_start(status_pos_frame_, Gtk::PACK_EXPAND_WIDGET);
  status_box_.pack_start(status_mode_frame_, Gtk::PACK_SHRINK);
  status_box_.pack_start(status_enc_frame_, Gtk::PACK_SHRINK);
  status_box_.pack_start(status_find_frame_, Gtk::PACK_SHRINK);
  status_box_.pack_start(status_bytes_frame_, Gtk::PACK_SHRINK);

  root_.pack_start(status_box_, Gtk::PACK_SHRINK);
}

void MainWindow::build_menus() {
  add_accel_group(Gtk::AccelGroup::create());

  // ---- File ----
  auto* file_menu = Gtk::manage(new Gtk::Menu());
  auto* file_item = Gtk::manage(new Gtk::MenuItem("_File", true));
  file_item->set_submenu(*file_menu);
  menubar_.append(*file_item);

  auto* new_i = Gtk::manage(new Gtk::MenuItem("_New", true));
  new_i->signal_activate().connect(sigc::mem_fun(*this, &MainWindow::on_new));
  new_i->add_accelerator("activate", get_accel_group(), GDK_KEY_n,
                         Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  file_menu->append(*new_i);

  auto* open_i = Gtk::manage(new Gtk::MenuItem("_Open…", true));
  open_i->signal_activate().connect(sigc::mem_fun(*this, &MainWindow::on_open));
  open_i->add_accelerator("activate", get_accel_group(), GDK_KEY_o,
                          Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  file_menu->append(*open_i);

  auto* recent_item = Gtk::manage(new Gtk::MenuItem("Open _Recent", true));
  recents_menu_ = Gtk::manage(new Gtk::Menu());
  recent_item->set_submenu(*recents_menu_);
  file_menu->append(*recent_item);

  file_menu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));

  auto* save_i = Gtk::manage(new Gtk::MenuItem("_Save", true));
  save_i->signal_activate().connect(sigc::mem_fun(*this, &MainWindow::on_save));
  save_i->add_accelerator("activate", get_accel_group(), GDK_KEY_s,
                          Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  file_menu->append(*save_i);

  auto* save_as_i = Gtk::manage(new Gtk::MenuItem("Save _As…", true));
  save_as_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_save_as));
  save_as_i->add_accelerator("activate", get_accel_group(), GDK_KEY_s,
                             Gdk::CONTROL_MASK | Gdk::SHIFT_MASK,
                             Gtk::ACCEL_VISIBLE);
  file_menu->append(*save_as_i);

  file_menu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));

  auto* page_setup_i = Gtk::manage(new Gtk::MenuItem("Page Set_up…", true));
  page_setup_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_page_setup));
  file_menu->append(*page_setup_i);

  auto* print_i = Gtk::manage(new Gtk::MenuItem("_Print…", true));
  print_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_print));
  print_i->add_accelerator("activate", get_accel_group(), GDK_KEY_p,
                           Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  file_menu->append(*print_i);

  file_menu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));

  auto* close_i = Gtk::manage(new Gtk::MenuItem("_Close", true));
  close_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_close));
  close_i->add_accelerator("activate", get_accel_group(), GDK_KEY_w,
                           Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  file_menu->append(*close_i);

  auto* exit_i = Gtk::manage(new Gtk::MenuItem("E_xit", true));
  exit_i->signal_activate().connect(sigc::mem_fun(*this, &MainWindow::on_exit));
  exit_i->add_accelerator("activate", get_accel_group(), GDK_KEY_q,
                          Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  file_menu->append(*exit_i);

  // ---- Edit ----
  auto* edit_menu = Gtk::manage(new Gtk::Menu());
  auto* edit_item = Gtk::manage(new Gtk::MenuItem("_Edit", true));
  edit_item->set_submenu(*edit_menu);
  menubar_.append(*edit_item);
  // Refresh Undo/Redo when the Edit menu is opened so items always match
  // buffer->can_undo() / can_redo() (covers keyboard undo/redo paths).
  edit_menu->signal_map().connect(
      sigc::mem_fun(*this, &MainWindow::update_undo_redo_sensitivity));

  undo_item_ = Gtk::manage(new Gtk::MenuItem("_Undo", true));
  undo_item_->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_undo));
  undo_item_->add_accelerator("activate", get_accel_group(), GDK_KEY_z,
                              Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  edit_menu->append(*undo_item_);

  redo_item_ = Gtk::manage(new Gtk::MenuItem("_Redo", true));
  redo_item_->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_redo));
  redo_item_->add_accelerator("activate", get_accel_group(), GDK_KEY_z,
                              Gdk::CONTROL_MASK | Gdk::SHIFT_MASK,
                              Gtk::ACCEL_VISIBLE);
  // Also Ctrl+Y
  redo_item_->add_accelerator("activate", get_accel_group(), GDK_KEY_y,
                              Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  edit_menu->append(*redo_item_);

  edit_menu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));

  auto* cut_i = Gtk::manage(new Gtk::MenuItem("Cu_t", true));
  cut_i->signal_activate().connect(sigc::mem_fun(*this, &MainWindow::on_cut));
  cut_i->add_accelerator("activate", get_accel_group(), GDK_KEY_x,
                         Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  edit_menu->append(*cut_i);

  auto* copy_i = Gtk::manage(new Gtk::MenuItem("_Copy", true));
  copy_i->signal_activate().connect(sigc::mem_fun(*this, &MainWindow::on_copy));
  copy_i->add_accelerator("activate", get_accel_group(), GDK_KEY_c,
                          Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  edit_menu->append(*copy_i);

  auto* paste_i = Gtk::manage(new Gtk::MenuItem("_Paste", true));
  paste_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_paste));
  paste_i->add_accelerator("activate", get_accel_group(), GDK_KEY_v,
                           Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  edit_menu->append(*paste_i);

  edit_menu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));

  auto* sel_i = Gtk::manage(new Gtk::MenuItem("Select _All", true));
  sel_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_select_all));
  sel_i->add_accelerator("activate", get_accel_group(), GDK_KEY_a,
                         Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  edit_menu->append(*sel_i);

  edit_menu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));

  // Notepad-like: Find under Edit (Search menu keeps a duplicate entry).
  auto* edit_find_i = Gtk::manage(new Gtk::MenuItem("_Find…", true));
  edit_find_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_find));
  edit_find_i->add_accelerator("activate", get_accel_group(), GDK_KEY_f,
                               Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  edit_menu->append(*edit_find_i);

  // ---- Search ----
  auto* search_menu = Gtk::manage(new Gtk::Menu());
  auto* search_item = Gtk::manage(new Gtk::MenuItem("_Search", true));
  search_item->set_submenu(*search_menu);
  menubar_.append(*search_item);

  auto* find_i = Gtk::manage(new Gtk::MenuItem("_Find…", true));
  find_i->signal_activate().connect(sigc::mem_fun(*this, &MainWindow::on_find));
  find_i->add_accelerator("activate", get_accel_group(), GDK_KEY_f,
                          Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  search_menu->append(*find_i);

  auto* find_next_i = Gtk::manage(new Gtk::MenuItem("Find _Next", true));
  find_next_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_find_next));
  find_next_i->add_accelerator("activate", get_accel_group(), GDK_KEY_F3,
                               Gdk::ModifierType(0), Gtk::ACCEL_VISIBLE);
  search_menu->append(*find_next_i);

  auto* goto_i = Gtk::manage(new Gtk::MenuItem("_Go to Line…", true));
  goto_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_go_to_line));
  goto_i->add_accelerator("activate", get_accel_group(), GDK_KEY_g,
                          Gdk::CONTROL_MASK, Gtk::ACCEL_VISIBLE);
  search_menu->append(*goto_i);

  // ---- Text ----
  auto* text_menu = Gtk::manage(new Gtk::Menu());
  auto* text_item = Gtk::manage(new Gtk::MenuItem("_Text", true));
  text_item->set_submenu(*text_menu);
  menubar_.append(*text_item);

  wrap_item_ = Gtk::manage(new Gtk::CheckMenuItem("_Wrap Text", true));
  wrap_item_->set_active(app_.wrap_text());
  wrap_item_->signal_toggled().connect(
      sigc::mem_fun(*this, &MainWindow::on_toggle_wrap));
  text_menu->append(*wrap_item_);

  line_numbers_item_ =
      Gtk::manage(new Gtk::CheckMenuItem("Show Line _Numbers", true));
  line_numbers_item_->set_active(true);
  line_numbers_item_->signal_toggled().connect(
      sigc::mem_fun(*this, &MainWindow::on_toggle_line_numbers));
  text_menu->append(*line_numbers_item_);

  auto* tab_i = Gtk::manage(new Gtk::MenuItem("_Tab Width…", true));
  tab_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_tab_width));
  text_menu->append(*tab_i);

  auto* font_under_text = Gtk::manage(new Gtk::MenuItem("_Font…", true));
  font_under_text->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_font));
  text_menu->append(*font_under_text);

  text_menu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));

  // Section titles are bold labels, not greyed commands. They do not activate.
  auto add_section = [](Gtk::Menu* menu, const char* title) {
    auto* item = Gtk::manage(new Gtk::MenuItem());
    auto* label = Gtk::manage(new Gtk::Label());
    label->set_markup(std::string("<b>") + title + "</b>");
    label->set_halign(Gtk::ALIGN_START);
    label->set_margin_start(8);
    label->set_margin_end(8);
    label->set_margin_top(2);
    item->add(*label);
    item->signal_select().connect([item]() { item->deselect(); });
    item->signal_button_press_event().connect(
        [](GdkEventButton*) { return true; });
    item->signal_activate().connect([]() {});
    menu->append(*item);
  };

  // Save with Encoding only changes how the text is written. Reopen with
  // Encoding re-reads the bytes on disk (round 9 E-1).
  add_section(text_menu, "Save with Encoding");

  Gtk::RadioMenuItem::Group enc_group;
  enc_utf8_item_ =
      Gtk::manage(new Gtk::RadioMenuItem(enc_group, "_UTF-8", true));
  enc_utf8_item_->set_active(true);
  enc_utf8_item_->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_encoding_utf8));
  text_menu->append(*enc_utf8_item_);

  enc_latin1_item_ = Gtk::manage(
      new Gtk::RadioMenuItem(enc_group, "_Latin-1 (ISO-8859-1)", true));
  enc_latin1_item_->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_encoding_latin1));
  text_menu->append(*enc_latin1_item_);

  enc_utf16le_item_ =
      Gtk::manage(new Gtk::RadioMenuItem(enc_group, "UTF-16 L_E", true));
  enc_utf16le_item_->signal_activate().connect([this]() {
    on_save_encoding_item(enc_utf16le_item_, "UTF-16LE");
  });
  text_menu->append(*enc_utf16le_item_);

  enc_utf16be_item_ =
      Gtk::manage(new Gtk::RadioMenuItem(enc_group, "UTF-16 _BE", true));
  enc_utf16be_item_->signal_activate().connect([this]() {
    on_save_encoding_item(enc_utf16be_item_, "UTF-16BE");
  });
  text_menu->append(*enc_utf16be_item_);

  reopen_enc_item_ =
      Gtk::manage(new Gtk::MenuItem("_Reopen with Encoding", true));
  auto* reopen_menu = Gtk::manage(new Gtk::Menu());
  const std::pair<const char*, const char*> reopen_choices[] = {
      {"UTF-_8", "UTF-8"},
      {"_Latin-1 (ISO-8859-1)", "ISO-8859-1"},
      {"UTF-16 L_E", "UTF-16LE"},
      {"UTF-16 _BE", "UTF-16BE"},
  };
  for (const auto& choice : reopen_choices) {
    auto* item = Gtk::manage(new Gtk::MenuItem(choice.first, true));
    const std::string enc = choice.second;
    item->signal_activate().connect([this, enc]() { reopen_with_encoding(enc); });
    reopen_menu->append(*item);
  }
  reopen_enc_item_->set_submenu(*reopen_menu);
  text_menu->append(*reopen_enc_item_);

  text_menu->append(*Gtk::manage(new Gtk::SeparatorMenuItem()));
  add_section(text_menu, "Open Next File As");

  Gtk::RadioMenuItem::Group open_group;
  // Distinct from the encoding radios, which already use U and L.
  open_utf8_item_ =
      Gtk::manage(new Gtk::RadioMenuItem(open_group, "Next file: UTF-_8", true));
  open_utf8_item_->set_active(true);
  open_utf8_item_->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_open_pref_utf8));
  text_menu->append(*open_utf8_item_);

  open_latin1_item_ = Gtk::manage(new Gtk::RadioMenuItem(
      open_group, "Next file: Latin-_1", true));
  open_latin1_item_->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_open_pref_latin1));
  text_menu->append(*open_latin1_item_);

  // ---- Help ----
  auto* help_menu = Gtk::manage(new Gtk::Menu());
  auto* help_item = Gtk::manage(new Gtk::MenuItem("_Help", true));
  help_item->set_submenu(*help_menu);
  menubar_.append(*help_item);

  auto* about_i = Gtk::manage(new Gtk::MenuItem("_About Lunduke Edit", true));
  about_i->signal_activate().connect(
      sigc::mem_fun(*this, &MainWindow::on_about));
  help_menu->append(*about_i);
}

void MainWindow::clear_document_search_pins() {
  clear_selection_only_range();
  clear_extend_anchor();
  last_match_valid_ = false;
}

void MainWindow::load_seed_sample() {
  // Fresh window / first launch: blank untitled document (no demo text).
  clear_document_search_pins();
  seeding_ = true;
  auto buf = buffer();
  buf->begin_not_undoable_action();
  clear_find_highlights();
  buf->set_text("");
  buf->end_not_undoable_action();
  buf->set_modified(false);
  drop_swap_history();
  save_buffer_ = buf;
  file_path_.clear();
  encoding_ = "UTF-8";
  saved_encoding_ = "UTF-8";
  reset_document_extras();
  encoding_dirty_ = false;
  newline_style_ = NewlineStyle::Lf;
  saved_newline_style_ = NewlineStyle::Lf;
  source_lines_.clear();
  clear_ending_history();
  loaded_bytes_.clear();
  loaded_text_.clear();
  loaded_bytes_valid_ = false;
  have_file_id_ = false;
  file_missing_ = false;
  file_unreadable_ = false;
  disk_error_noted_ = false;
  note_loaded_text("");
  set_dirty(false);
  seeding_ = false;
  long_line_present_ = false;
  long_window_line_ = -1;
  long_window_dirty_ = false;
  sync_encoding_radios();
  update_title();
  update_status();
  update_undo_redo_sensitivity();
  if (gutter_) {
    gutter_->refresh();
  }
  buf->place_cursor(buf->begin());
  maybe_restore_wrap();
  update_status();
}

bool MainWindow::confirm_large_open(const std::string& path) {
#ifdef LUNDUKE_EDIT_TEST_HOOKS
  if (test_mode()) {
    if (test_during_large_confirm_) {
      test_during_large_confirm_(this);
    }
    return test_large() != nullptr;
  }
#endif
  Gtk::MessageDialog dlg(
      *this,
      "This file is larger than 32 MiB.",
      false, Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
  dlg.set_secondary_text(
      "Opening \"" + path +
      "\" may use a lot of memory. Open it anyway?");
  dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dlg.add_button("_Open", Gtk::RESPONSE_ACCEPT);
  dlg.set_default_response(Gtk::RESPONSE_CANCEL);
  return run_window_modal(dlg) == Gtk::RESPONSE_ACCEPT;
}

bool MainWindow::edits_path(const std::string& path) const {
  if (file_path_.empty() || path.empty()) {
    return false;
  }
  return canonical_path(file_path_) == canonical_path(path);
}

bool MainWindow::open_file(const std::string& path,
                           bool discard_already_confirmed) {
  if (opening_) {
    app_.defer_open(path);
    return false;
  }
  if (MainWindow* other = app_.find_window_editing(path)) {
    if (other != this) {
      other->present();
      // The discard prompt File → Open already showed was for this window.
      // The window that has the path still has to ask if its own buffer
      // is dirty, then re-read when the inode or mtime changed.
      return other->open_file(path, false);
    }
    present();
    opening_ = true;
    app_.push_reentry();
    const bool ok = reopen_same_path(path, discard_already_confirmed);
    opening_ = false;
    app_.pop_reentry();
    return ok;
  }
  opening_ = true;
  app_.push_reentry();
  const bool ok = open_file_body(path);
  opening_ = false;
  app_.pop_reentry();
  return ok;
}

bool MainWindow::reopen_same_path(const std::string& path,
                                  bool discard_already_confirmed) {
  const DiskCheck disk = file_on_disk(path, file_path_, have_file_id_, file_dev_,
                                      file_ino_, file_mtime_sec_,
                                      file_mtime_nsec_);
  if (disk.kind == DiskIdentity::Error) {
    // The buffer stays. Say why once: the close question may already have
    // named this failure, and Save must not open another dialog for it.
    last_open_error_ = disk.message;
    file_unreadable_ = true;
    set_dirty(true);
    if (!disk_error_noted_) {
      report_error("Could not check the file on disk.", disk.message);
      disk_error_noted_ = true;
    }
    return false;
  }
  if (disk.kind == DiskIdentity::Missing) {
    // Re-reading cannot succeed. Keep the buffer and mark it so Close asks.
    file_missing_ = true;
    file_unreadable_ = false;
    disk_error_noted_ = false;
    set_dirty(true);
    last_open_error_ = disk.message;
    report_error("This file was deleted.", path);
    return false;
  }
  const bool changed = disk.kind == DiskIdentity::Changed;
  // Unchanged on disk and the buffer is the loaded text: just show it.
  if (!changed && !dirty_) {
    return true;
  }
  // A dirty buffer is replaced only after the unsaved-changes prompt.
  // File → Open already asked; don't ask a second time.
  if (dirty_ && !discard_already_confirmed) {
    if (!changed) {
      return true;
    }
    if (!confirm_discard_or_save()) {
      return false;
    }
    // Save wrote this buffer. If that brought the file back in sync, stop.
    // A failed save returns false from confirm_discard_or_save.
    const DiskCheck again =
        file_on_disk(path, file_path_, have_file_id_, file_dev_, file_ino_,
                     file_mtime_sec_, file_mtime_nsec_);
    if (!dirty_ && again.kind == DiskIdentity::Unchanged) {
      return true;
    }
  }
  if (!changed && !dirty_) {
    return true;
  }
  return open_file_body(path);
}

bool MainWindow::open_file_or_new(const std::string& path) {
  // Only a path that is not there at all (not a dangling symlink, not a
  // missing parent component that is a file) starts a new document. A
  // missing parent directory is reported when Save tries to write.
  struct stat st {};
  if (opening_ || loading_ || path.empty() || ::lstat(path.c_str(), &st) == 0 ||
      errno != ENOENT) {
    return open_file(path);
  }
  if (!is_empty_untitled()) {
    return open_file(path);
  }
  bind_new_file(path);
  return true;
}

void MainWindow::bind_new_file(const std::string& path) {
  clear_to_new_document();
  file_path_ = path;
  have_file_id_ = false;
  last_open_error_.clear();
  update_title();
  update_status();
}

bool MainWindow::open_file_body(const std::string& path) {
  if (!start_async_load(path)) {
    return false;
  }
  pump_async_load();
  const bool ok = load_ && load_->success;
  const bool close_after = load_ && load_->close_after;
  end_load_chrome();
  loading_ = false;
  if (load_) {
    load_->active = false;
    load_->window = nullptr;
    if (load_->cancellable) {
      load_->cancellable->cancel();
    }
  }
  load_.reset();
  app_.on_window_load_finished();
  if (close_after) {
    on_delete_event(nullptr);
  }
  return ok;
}

void MainWindow::cancel_load_for_quit() {
  if (loading_ && load_) {
    load_->cancel = true;
    if (load_->cancellable) {
      load_->cancellable->cancel();
    }
  }
}

void MainWindow::begin_load_chrome(const std::string& path) {
  load_saved_editable_ = text_view_.get_editable();
  text_view_.set_editable(false);
  // Status first, then the cursor, then map. present() can map
  // synchronously, and the map handler must already see Opening.
  const std::string base = Glib::path_get_basename(path);
  status_find_.set_text(Glib::ustring("Opening ") + base + "…");
  status_find_frame_.show();
  if (!get_realized()) {
    realize();
  }
  auto display = get_display();
  if (!display) {
    display = Gdk::Display::get_default();
  }
  if (display && !load_watch_) {
    load_watch_ = Gdk::Cursor::create(display, Gdk::WATCH);
  }
  if (load_watch_) {
    if (auto win = get_window()) {
      win->set_cursor(load_watch_);
    }
    if (auto twin = text_view_.get_window(Gtk::TEXT_WINDOW_TEXT)) {
      twin->set_cursor(load_watch_);
    }
  }
  // Every open path (argv, Ctrl+O, Open Recent, drag-and-drop,
  // GApplication open) comes through here. Map before the read so a
  // slow CPU shows the window while the file is still loading.
  present();
}

void MainWindow::end_load_chrome() {
  unpark_document_view();
  text_view_.set_editable(load_saved_editable_);
  if (auto win = get_window()) {
    win->set_cursor(Glib::RefPtr<Gdk::Cursor>());
  }
  if (auto twin = text_view_.get_window(Gtk::TEXT_WINDOW_TEXT)) {
    twin->set_cursor(Glib::RefPtr<Gdk::Cursor>());
  }
  if (status_find_.get_text().find("Opening") == 0) {
    set_find_count(-1, false);
  }
#ifdef LUNDUKE_EDIT_TEST_HOOKS
  if (g_getenv("LUNDUKE_EDIT_TEST_ARGV_CHILD") != nullptr) {
    g_print("ARGV_READY\n");
    fflush(stdout);
  }
#endif
}

void MainWindow::note_load_progress(int pct) {
  if (!load_) {
    return;
  }
  if (pct < 0) {
    pct = 0;
  }
  if (pct > 99) {
    pct = 99;
  }
  if (pct < load_->progress) {
    return;
  }
  load_->progress = pct;
  update_load_status();
}

void MainWindow::update_load_status() {
  if (!load_) {
    return;
  }
  const Glib::ustring text = "Opening " + load_->base_name + "… " +
                             std::to_string(load_->progress) + "%";
  status_find_.set_text(text);
  status_find_frame_.show();
#ifdef LUNDUKE_EDIT_TEST_HOOKS
  if (g_getenv("LUNDUKE_EDIT_TEST_ARGV_CHILD") != nullptr) {
    g_print("ARGV_PROGRESS %d\n", load_->progress);
    fflush(stdout);
  }
#endif
}

void MainWindow::reveal_loaded_view() {
  // The caret is placed at the start before this runs, so the first
  // paint measures the top of the file rather than the last line.
  unpark_document_view();
}

void MainWindow::pump_async_load() {
  while (load_ && load_->active) {
    g_main_context_iteration(nullptr, TRUE);
  }
}

void MainWindow::fail_async_load(const std::shared_ptr<LoadState>& state,
                                 const std::string& primary,
                                 const std::string& secondary) {
  if (!state || state->window != this) {
    return;
  }
  state->idle.disconnect();
  state->active = false;
  state->success = false;
  if (state->undo_open) {
    try {
      if (auto buf = buffer()) {
        buf->end_not_undoable_action();
      }
    } catch (...) {
    }
    state->undo_open = false;
  }
  if (state->mutated) {
    restore_buffer_after_failed_load(state->previous_text,
                                     state->previous_modified,
                                     state->previous_encoding,
                                     state->previous_newlines);
    state->mutated = false;
  }
  seeding_ = false;
  // The error dialog must not sit over a stale "Opening… 80%" (round 9 E-5).
  if (status_find_.get_text().find("Opening") == 0) {
    set_find_count(-1, false);
  }
  if (!primary.empty()) {
    if (primary == "Could not open file." ||
        primary == "File is too large to open.") {
      last_open_error_ = secondary.empty() ? state->path : secondary;
    } else if (primary.find("null byte") != std::string::npos) {
      last_open_error_ = primary;
    }
    report_error(primary, secondary.empty() ? state->path : secondary);
  }
}

void MainWindow::abort_async_load(const std::shared_ptr<LoadState>& state) {
  if (!state || state->window != this) {
    return;
  }
  state->idle.disconnect();
  state->cancel = true;
  state->active = false;
  state->success = false;
  if (state->undo_open) {
    try {
      if (auto buf = buffer()) {
        buf->end_not_undoable_action();
      }
    } catch (...) {
    }
    state->undo_open = false;
  }
  if (state->mutated) {
    restore_buffer_after_failed_load(state->previous_text,
                                     state->previous_modified,
                                     state->previous_encoding,
                                     state->previous_newlines);
    state->mutated = false;
  }
  seeding_ = false;
}

void MainWindow::finish_async_load(const std::shared_ptr<LoadState>& state) {
  if (!state) {
    return;
  }
  state->idle.disconnect();
  state->active = false;
  state->success = true;
}

void MainWindow::schedule_load_read(const std::shared_ptr<LoadState>& state) {
  if (!state || !state->stream || state->cancel || state->window != this) {
    abort_async_load(state);
    return;
  }
  const int gen = state->generation;
  state->stream->read_bytes_async(
      kLoadReadBytes,
      [state, gen](const Glib::RefPtr<Gio::AsyncResult>& result) {
        if (!state->window || state->generation != gen) {
          try {
            if (state->stream) {
              state->stream->read_bytes_finish(result);
            }
          } catch (...) {
          }
          return;
        }
        state->window->on_load_chunk(state, result);
      },
      state->cancellable, Glib::PRIORITY_DEFAULT);
}

void MainWindow::begin_load_stream(const std::shared_ptr<LoadState>& state) {
  const int gen = state->generation;
  state->file->read_async(
      [state, gen](const Glib::RefPtr<Gio::AsyncResult>& result) {
        if (!state->window || state->generation != gen) {
          try {
            state->file->read_finish(result);
          } catch (...) {
          }
          return;
        }
        state->window->on_load_opened(state, result);
      },
      state->cancellable, Glib::PRIORITY_DEFAULT);
}

bool MainWindow::start_async_load(const std::string& path) {
  const std::size_t cap = max_open_bytes();
  const std::size_t hard = max_open_hard_bytes();
  struct stat size_st {};
  if (::stat(path.c_str(), &size_st) == 0 && S_ISREG(size_st.st_mode) &&
      size_st.st_size > 0 &&
      static_cast<std::size_t>(size_st.st_size) > hard) {
    last_open_error_ = hard_open_refusal(hard);
    report_error("File is too large to open.", last_open_error_);
    return false;
  }

  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    last_open_error_ = open_failure_text(path, errno, false, false);
    report_error("Could not open file.", last_open_error_);
    return false;
  }
  struct stat st {};
  if (fstat(fd, &st) != 0) {
    const int err = errno;
    ::close(fd);
    last_open_error_ = open_failure_text(path, err, false, false);
    report_error("Could not open file.", last_open_error_);
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    const bool directory = S_ISDIR(st.st_mode);
    ::close(fd);
    last_open_error_ =
        open_failure_text(path, directory ? EISDIR : 0, true, directory);
    report_error("Could not open file.", last_open_error_);
    return false;
  }
  ::close(fd);

  std::size_t limit = cap;
  bool allow_grow = true;
  if (st.st_size > 0 && static_cast<std::size_t>(st.st_size) > cap) {
    if (!confirm_large_open(path)) {
      return false;
    }
    limit = hard;
    allow_grow = false;
  }

  auto state = std::make_shared<LoadState>();
  state->window = this;
  state->cancellable = Gio::Cancellable::create();
  state->file = Gio::File::create_for_path(path);
  state->path = path;
  state->forced_encoding = reopen_forced_;
  state->max_bytes = limit;
  state->hard_bytes = hard;
  state->allow_grow = allow_grow;
  state->active = true;
  state->base_name = Glib::path_get_basename(path);
  if (st.st_size > 0) {
    state->file_size = static_cast<std::size_t>(st.st_size);
  }
  try {
    if (st.st_size > 0) {
      auto hint = static_cast<std::size_t>(st.st_size);
      if (hint > limit) {
        hint = limit;
      }
      state->raw.reserve(hint);
    }
  } catch (const std::bad_alloc&) {
    report_error("Not enough memory to open this file.", path);
    return false;
  }

  load_ = state;
  loading_ = true;
  begin_load_chrome(path);
  begin_load_stream(state);
  return true;
}

void MainWindow::on_load_opened(const std::shared_ptr<LoadState>& state,
                                const Glib::RefPtr<Gio::AsyncResult>& result) {
  if (!state || state->window != this) {
    return;
  }
  try {
    state->stream = state->file->read_finish(result);
  } catch (const Gio::Error& err) {
    if (err.code() == Gio::Error::CANCELLED || state->cancel) {
      abort_async_load(state);
      return;
    }
    fail_async_load(state, "Could not open file.", err.what());
    return;
  } catch (const Glib::Error& err) {
    if (state->cancel) {
      abort_async_load(state);
      return;
    }
    fail_async_load(state, "Could not open file.", err.what());
    return;
  }
  if (state->cancel) {
    abort_async_load(state);
    return;
  }
  schedule_load_read(state);
}

void MainWindow::on_load_chunk(const std::shared_ptr<LoadState>& state,
                               const Glib::RefPtr<Gio::AsyncResult>& result) {
  if (!state || state->window != this) {
    return;
  }
  Glib::RefPtr<Glib::Bytes> bytes;
  try {
    bytes = state->stream->read_bytes_finish(result);
  } catch (const Gio::Error& err) {
    if (err.code() == Gio::Error::CANCELLED || state->cancel) {
      abort_async_load(state);
      return;
    }
    fail_async_load(state, "Could not open file.", err.what());
    return;
  } catch (const Glib::Error& err) {
    if (state->cancel) {
      abort_async_load(state);
      return;
    }
    fail_async_load(state, "Could not open file.", err.what());
    return;
  }
  if (state->cancel) {
    abort_async_load(state);
    return;
  }
  gsize n = 0;
  const auto* data =
      bytes ? static_cast<const char*>(bytes->get_data(n)) : nullptr;
  if (n == 0 || data == nullptr) {
    state->phase = LoadState::Phase::Insert;
    state->idle = Glib::signal_idle().connect(
        [state]() {
          if (!state->window) {
            return false;
          }
          return state->window->on_load_idle(state);
        },
        kResponsivePriority);
    return;
  }
  if (n > state->max_bytes || state->raw.size() > state->max_bytes - n) {
    if (state->allow_grow) {
      state->raw.clear();
      state->raw.shrink_to_fit();
      if (!confirm_large_open(state->path)) {
        abort_async_load(state);
        return;
      }
      state->allow_grow = false;
      state->max_bytes = state->hard_bytes;
      ++state->generation;
      if (state->cancellable) {
        state->cancellable->cancel();
      }
      state->cancellable = Gio::Cancellable::create();
      state->stream.reset();
      try {
        state->raw.reserve(std::min(state->hard_bytes, state->max_bytes));
      } catch (const std::bad_alloc&) {
        fail_async_load(state, "Not enough memory to open this file.",
                        state->path);
        return;
      }
      begin_load_stream(state);
      return;
    }
    state->raw.clear();
    fail_async_load(state, "File is too large to open.",
                    hard_open_refusal(state->hard_bytes));
    return;
  }
  try {
    state->raw.append(data, n);
  } catch (const std::bad_alloc&) {
    state->raw.clear();
    fail_async_load(state, "Not enough memory to open this file.", state->path);
    return;
  }
  if (state->file_size > 0) {
    int pct = static_cast<int>((state->raw.size() * 80) / state->file_size);
    if (pct > 80) {
      pct = 80;
    }
    note_load_progress(pct);
  } else if (!state->raw.empty()) {
    note_load_progress(10);
  } else {
    update_load_status();
  }
  schedule_load_read(state);
}

bool MainWindow::slice_load_drain(const std::shared_ptr<LoadState>& state,
                                  gint64 t0) {
  state->draining = true;
  auto buf = buffer();
  // Freeing a multi-million-line buffer in one erase is itself a stall,
  // and the ping waiting on this idle would count it. Drop the text in
  // short pieces while the view stays parked, then restore.
  if (buf && state->mutated && buf->get_char_count() > 2000 && !view_parked_) {
    park_document_view();
  }
  if (buf && state->mutated && buf->get_char_count() > 2048) {
    bool did = false;
    while (buf->get_char_count() > 0) {
      if (did && g_get_monotonic_time() - t0 > kLoadSliceUs) {
        return true;
      }
      const int n = buf->get_char_count();
      const int slice = std::min(1024, n);
      buf->erase(buf->get_iter_at_offset(n - slice), buf->get_iter_at_offset(n));
      did = true;
    }
  }
  abort_async_load(state);
  return false;
}

bool MainWindow::slice_load_decode(const std::shared_ptr<LoadState>& state,
                                   gint64 t0) {
  auto expired = [&]() {
    return g_get_monotonic_time() - t0 > kLoadSliceUs;
  };
  try {
    if (!state->original_copied) {
      state->original = state->raw;
      state->original_copied = true;
      // UTF-16 is converted to UTF-8 before newline handling, which works
      // on bytes. The original bytes stay in state->original.
      {
        const std::string& forced = state->forced_encoding;
        bool bom = false;
        const char* u16 = nullptr;
        if (is_utf16(forced)) {
          u16 = forced.c_str();
          bool detected_bom = false;
          const char* d = detect_utf16(state->raw, &detected_bom);
          bom = detected_bom && d != nullptr && forced == d;
        } else if (forced.empty()) {
          u16 = detect_utf16(state->raw, &bom);
        }
        if (u16 != nullptr) {
          const std::size_t skip = bom ? 2 : 0;
          std::string utf8;
          bool ok = true;
          try {
            utf8 = Glib::convert(state->raw.substr(skip), "UTF-8", u16);
          } catch (const Glib::ConvertError&) {
            ok = false;
          }
          if (!ok && !forced.empty()) {
            fail_async_load(state, "This file is not valid UTF-16 text.",
                            state->path);
            return false;
          }
          if (ok) {
            state->raw.swap(utf8);
            state->utf16 = true;
            state->bom = bom;
            state->encoding = u16;
          }
        }
      }
      if (!state->utf16) {
        const gchar* bad = nullptr;
        if (!g_utf8_validate(state->raw.data(),
                             static_cast<gssize>(state->raw.size()), &bad)) {
          state->invalid_offset = static_cast<long long>(bad - state->raw.data());
        }
        if ((state->forced_encoding.empty() ||
             state->forced_encoding == "UTF-8") &&
            (state->invalid_offset < 0 ||
             state->forced_encoding == "UTF-8") &&
            state->raw.size() >= 3 &&
            static_cast<unsigned char>(state->raw[0]) == 0xEF &&
            static_cast<unsigned char>(state->raw[1]) == 0xBB &&
            static_cast<unsigned char>(state->raw[2]) == 0xBF) {
          state->raw.erase(0, 3);
          state->bom = true;
          if (state->invalid_offset >= 3) {
            state->invalid_offset -= 3;
          }
        }
      }
      state->has_cr =
          std::memchr(state->raw.data(), '\r', state->raw.size()) != nullptr;
      state->saw_nul =
          std::memchr(state->raw.data(), '\0', state->raw.size()) != nullptr;
      if (state->saw_nul) {
        fail_async_load(
            state, "This file contains a null byte and cannot be opened as text.",
            state->path);
        return false;
      }
      state->norm_out.reserve(state->raw.size());
      state->kinds.reserve(std::min(state->raw.size(), state->raw.size() / 4 + 2));
      if (expired()) {
        return true;
      }
    }
    if (!state->norm_done) {
      const std::string& raw = state->raw;
      bool did = false;
      while (state->norm_at < raw.size()) {
        if (did && expired()) {
          const std::size_t denom = std::max<std::size_t>(raw.size(), 1);
          const int pct =
              80 + static_cast<int>((state->norm_at * 8) / denom);
          note_load_progress(std::min(pct, 87));
          return true;
        }
        const std::size_t batch =
            std::min(raw.size(), state->norm_at + static_cast<std::size_t>(16384));
        if (!state->has_cr) {
          state->norm_out.append(raw, state->norm_at, batch - state->norm_at);
          for (std::size_t i = state->norm_at; i < batch; ++i) {
            if (raw[i] == '\n') {
              state->kinds.push_back('n');
              ++state->norm_lf;
              state->norm_run = 0;
            } else if (++state->norm_run >=
                       static_cast<std::size_t>(kLongLineChars)) {
              state->saw_long = true;
              if (state->norm_run > kHugeLineChars) {
                state->saw_huge = true;
              }
            }
          }
          state->norm_at = batch;
        } else {
          while (state->norm_at < batch) {
            const char c = raw[state->norm_at];
            if (c == '\r') {
              if (state->norm_at + 1 < raw.size() &&
                  raw[state->norm_at + 1] == '\n') {
                ++state->norm_crlf;
                state->norm_out.append(state->norm_cur);
                state->norm_out.push_back('\n');
                state->kinds.push_back('c');
                state->norm_cur.clear();
                state->norm_run = 0;
                state->norm_at += 2;
              } else {
                ++state->norm_cr;
                state->norm_out.append(state->norm_cur);
                state->norm_out.push_back('\n');
                state->kinds.push_back('r');
                state->norm_cur.clear();
                state->norm_run = 0;
                ++state->norm_at;
              }
            } else if (c == '\n') {
              ++state->norm_lf;
              state->norm_out.append(state->norm_cur);
              state->norm_out.push_back('\n');
              state->kinds.push_back('n');
              state->norm_cur.clear();
              state->norm_run = 0;
              ++state->norm_at;
            } else {
              state->norm_cur.push_back(c);
              if (++state->norm_run >=
                  static_cast<std::size_t>(kLongLineChars)) {
                state->saw_long = true;
                if (state->norm_run > kHugeLineChars) {
                  state->saw_huge = true;
                }
              }
              ++state->norm_at;
            }
          }
        }
        did = true;
      }
      if (!state->has_cr) {
        if (state->norm_out.empty() || state->norm_out.back() != '\n') {
          if (!state->norm_out.empty()) {
            state->kinds.push_back(0);
          }
        }
      } else if (!state->norm_cur.empty()) {
        state->norm_out.append(state->norm_cur);
        state->kinds.push_back(0);
        state->norm_cur.clear();
      }
      state->newlines = NewlineStyle::Lf;
      if (state->norm_crlf > 0 && state->norm_crlf >= state->norm_lf &&
          state->norm_crlf >= state->norm_cr) {
        state->newlines = NewlineStyle::Crlf;
      } else if (state->norm_cr > 0 && state->norm_cr > state->norm_lf) {
        state->newlines = NewlineStyle::Cr;
      }
      state->norm_done = true;
      if (expired()) {
        return true;
      }
    }
    if (!state->chunk_done) {
      state->chunk_done = true;
      if (state->saw_huge) {
        state->virtual_breaks =
            insert_virtual_breaks(state->norm_out, state->kinds);
        if (state->virtual_breaks > 0) {
          // Display lines are short; the per-line long-line work stays off.
          state->saw_long = false;
        }
        if (expired()) {
          return true;
        }
      }
    }
    if (!state->text_ready) {
      const std::string& forced = state->forced_encoding;
      if (state->utf16) {
        state->text = Glib::ustring(state->norm_out);
      } else if (forced == "UTF-8") {
        if (state->invalid_offset < 0) {
          state->text = Glib::ustring(state->norm_out);
        } else {
          gchar* fixed = g_utf8_make_valid(
              state->norm_out.data(), static_cast<gssize>(state->norm_out.size()));
          state->text = Glib::ustring(fixed);
          g_free(fixed);
          state->replaced_invalid = true;
        }
        state->encoding = "UTF-8";
      } else if (forced == "ISO-8859-1") {
        state->text = Glib::convert(state->norm_out, "UTF-8", "ISO-8859-1");
        state->encoding = "ISO-8859-1";
      } else if (prefer_utf8_ || state->bom) {
        // ustring's string constructor keeps invalid UTF-8 and does not
        // throw, so a Latin-1 byte would be inserted as-is and the open
        // would fail the character-count check.
        if (g_utf8_validate(state->norm_out.data(),
                            static_cast<gssize>(state->norm_out.size()),
                            nullptr)) {
          state->text = Glib::ustring(state->norm_out);
          state->encoding = "UTF-8";
        } else {
          state->text = Glib::convert(state->norm_out, "UTF-8", "ISO-8859-1");
          state->encoding = "ISO-8859-1";
          state->latin1_fallback = true;
        }
      } else {
        const std::string charset =
            open_charset_.empty() ? "ISO-8859-1" : open_charset_;
        const std::string utf8 =
            Glib::convert(state->norm_out, "UTF-8", charset);
        state->text = utf8;
        state->encoding = charset;
      }
      state->text_ready = true;
      state->long_line = state->saw_long;
      state->expected_chars = static_cast<int>(state->text.length());
      if (text_contains_nul(state->text)) {
        fail_async_load(
            state, "This file contains a null byte and cannot be opened as text.",
            state->path);
        return false;
      }
      auto buf = buffer();
      state->previous_text = buf ? buf->get_text() : Glib::ustring();
      state->previous_modified = buf && buf->get_modified();
      state->previous_encoding = encoding_;
      state->previous_newlines = newline_style_;
      state->raw.clear();
      state->raw.shrink_to_fit();
      state->norm_out.clear();
      state->norm_out.shrink_to_fit();
      state->norm_cur.clear();
      state->decoded = true;
      state->phase = LoadState::Phase::Insert;
      note_load_progress(88);
    }
  } catch (const Glib::ConvertError& err) {
    fail_async_load(state, "Encoding error while opening.", err.what());
    return false;
  } catch (const std::bad_alloc&) {
    fail_async_load(state, "Not enough memory to open this file.", state->path);
    return false;
  }
  // Escape and expose run before the buffer is filled.
  return true;
}

bool MainWindow::slice_load_insert(const std::shared_ptr<LoadState>& state,
                                   gint64 t0) {
  auto buf = buffer();
  if (!buf) {
    fail_async_load(state, "Not enough memory to open this file.", state->path);
    return false;
  }
  if (!state->insert_started) {
    seeding_ = true;
    encoding_ = state->encoding;
    newline_style_ = state->newlines;
    long_line_present_ = false;
    long_window_line_ = -1;
    long_window_begin_ = 0;
    long_window_end_ = 0;
    clear_document_search_pins();
    clear_find_highlights();
    // Detach before inserting. An attached view shapes every new line
    // before the next idle, which is the multi-second open stall.
    park_document_view();
    state->mutated = true;
    try {
      buf->begin_not_undoable_action();
      state->undo_open = true;
    } catch (const std::bad_alloc&) {
      fail_async_load(state, "Not enough memory to open this file.",
                      state->path);
      return false;
    }
    state->insert_started = true;
  }
  // The window already holds the previous document. Inserting at the end
  // would append, and the character-count check would reject the open.
  // Drop the old text in slices while the view is parked so a large
  // buffer does not freeze the display before the new file appears.
  if (!state->insert_cleared) {
    bool did = false;
    try {
      while (buf->get_char_count() > 0) {
        if (did && g_get_monotonic_time() - t0 > kLoadSliceUs) {
          note_load_progress(88);
          return true;
        }
        const int n = buf->get_char_count();
        const int slice = std::min(32 * 1024, n);
        auto end = buf->end();
        auto start = end;
        if (!start.backward_chars(slice)) {
          start = buf->begin();
        }
        buf->erase(start, end);
        did = true;
      }
    } catch (const std::bad_alloc&) {
      fail_async_load(state, "Not enough memory to open this file.",
                      state->path);
      return false;
    }
    state->insert_cleared = true;
  }
  const char* data = state->text.data();
  const std::size_t total = state->text.bytes();
  bool did = false;
  try {
    while (state->insert_byte < total) {
      if (did && g_get_monotonic_time() - t0 > kLoadSliceUs) {
        const int pct =
            88 + static_cast<int>((state->insert_byte * 6) /
                                  std::max<std::size_t>(total, 1));
        note_load_progress(std::min(pct, 93));
        return true;
      }
      std::size_t n = std::min<std::size_t>(32u * 1024u, total - state->insert_byte);
      while (n > 0 && state->insert_byte + n < total &&
             (static_cast<unsigned char>(data[state->insert_byte + n]) & 0xC0) ==
                 0x80) {
        --n;
      }
      if (n == 0) {
        n = 1;
      }
      // ustring(const char*, n) copies n characters, not n bytes, and
      // reads past the slice when a character is more than one byte.
      const Glib::ustring piece(data + state->insert_byte,
                                data + state->insert_byte + n);
      buf->insert(buf->end(), piece);
      state->insert_byte += n;
      did = true;
    }
  } catch (const std::bad_alloc&) {
    fail_async_load(state, "Not enough memory to open this file.", state->path);
    return false;
  } catch (const Glib::ConvertError& err) {
    fail_async_load(state, "Encoding error while opening.", err.what());
    return false;
  }
  if (buf->get_char_count() != state->expected_chars) {
    fail_async_load(
        state, "This file contains a null byte and cannot be opened as text.",
        state->path);
    return false;
  }
  state->inserted = true;
  note_load_progress(94);
  return true;
}

bool MainWindow::slice_load_tag(const std::shared_ptr<LoadState>& state,
                                gint64 t0) {
  auto buf = buffer();
  if (!font_tag_ || !buf || buf->begin() == buf->end()) {
    state->tagged = true;
    return true;
  }
  const int total = buf->get_char_count();
  bool did = false;
  while (state->tag_at < total) {
    if (did && g_get_monotonic_time() - t0 > kLoadSliceUs) {
      note_load_progress(95);
      return true;
    }
    const int n = std::min(4096, total - state->tag_at);
    const bool modified = buf->get_modified();
    buf->apply_tag(font_tag_, buf->get_iter_at_offset(state->tag_at),
                   buf->get_iter_at_offset(state->tag_at + n));
    if (buf->get_modified() != modified) {
      buf->set_modified(modified);
    }
    state->tag_at += n;
    did = true;
  }
  state->tagged = true;
  note_load_progress(95);
  return true;
}

bool MainWindow::slice_load_lines(const std::shared_ptr<LoadState>& state,
                                  gint64 t0) {
  if (state->kinds.empty()) {
    if (!state->text.empty()) {
      remember_source_lines(state->text, state->kinds);
    }
    state->lines_ready = true;
    return true;
  }
  if (state->lines_at == 0) {
    source_lines_.clear();
    source_lines_.reserve(state->kinds.size() + 1);
  }
  bool did = false;
  while (state->lines_at < state->kinds.size()) {
    if (did && g_get_monotonic_time() - t0 > kLoadSliceUs) {
      note_load_progress(96);
      return true;
    }
    const std::size_t end =
        std::min(state->kinds.size(), state->lines_at + static_cast<std::size_t>(8192));
    for (; state->lines_at < end; ++state->lines_at) {
      SourceLine line;
      line.kind = state->kinds[state->lines_at];
      source_lines_.push_back(std::move(line));
    }
    did = true;
  }
  if (!source_lines_.empty() && source_lines_.back().kind != 0) {
    SourceLine phantom;
    phantom.kind = 0;
    source_lines_.push_back(std::move(phantom));
  }
  state->lines_ready = true;
  note_load_progress(96);
  return true;
}

bool MainWindow::on_load_idle(const std::shared_ptr<LoadState>& state) {
  if (!state || state->window != this || !state->active) {
    return false;
  }
  const gint64 t0 = g_get_monotonic_time();
  // Checked before every phase, including the one that publishes the
  // filename. A key that arrives during a slice is handled on the next
  // idle, which is why each slice stays on a short wall-clock budget.
  if (state->cancel || state->draining) {
    return slice_load_drain(state, t0);
  }
  if (!state->decoded) {
    return slice_load_decode(state, t0);
  }
  if (state->cancel) {
    return slice_load_drain(state, t0);
  }
  if (!state->inserted) {
    return slice_load_insert(state, t0);
  }
  if (state->cancel) {
    return slice_load_drain(state, t0);
  }
  if (!state->tagged) {
    return slice_load_tag(state, t0);
  }
  if (state->cancel) {
    return slice_load_drain(state, t0);
  }
  if (!state->lines_ready) {
    return slice_load_lines(state, t0);
  }
  if (state->cancel) {
    return slice_load_drain(state, t0);
  }
  // Attach after the per-line work. The expose measures the current
  // window, including one that was resized or maximized while parked.
  if (!state->revealed) {
    if (auto buf = buffer()) {
      buf->place_cursor(buf->begin());
    }
    reveal_loaded_view();
    state->revealed = true;
    note_load_progress(97);
    return true;
  }
  if (state->cancel) {
    return slice_load_drain(state, t0);
  }
  if (!commit_loaded_text(state)) {
    fail_async_load(state, "Not enough memory to open this file.", state->path);
    return false;
  }
  finish_async_load(state);
  return false;
}

bool MainWindow::commit_loaded_text(const std::shared_ptr<LoadState>& state) {
  auto buf = buffer();
  if (!buf || !state) {
    return false;
  }
  try {
    note_loaded_text(state->text);
    buf->set_modified(false);
    drop_swap_history();
    save_buffer_ = buf;
    file_path_ = state->path;
    saved_encoding_ = encoding_;
    encoding_dirty_ = false;
    saved_newline_style_ = state->newlines;
    loaded_bytes_ = std::move(state->original);
    loaded_text_ = state->text;
    loaded_bytes_valid_ = true;
    // Line kinds are copied in idle slices before the view is attached.
    // Doing it again here walked every line on the commit idle.
    if (!state->lines_ready) {
      remember_source_lines(state->text, state->kinds);
    }
    state->text.clear();
    clear_ending_history();
    remember_file_identity(state->path);
    file_missing_ = false;
    file_unreadable_ = false;
    disk_error_noted_ = false;
    set_dirty(false);
    if (state->undo_open) {
      buf->end_not_undoable_action();
      state->undo_open = false;
    }
    seeding_ = false;
    long_line_present_ = state->long_line;
    bom_ = state->bom;
    saved_bom_ = bom_;
    latin1_fallback_ = state->latin1_fallback;
    invalid_utf8_offset_ = state->invalid_offset;
    virtual_breaks_ = state->virtual_breaks;
    sync_encoding_radios();
    if (state->latin1_fallback) {
      show_info(InfoKind::InvalidUtf8,
                "This file is not valid UTF-8 (first invalid byte at offset " +
                    std::to_string(state->invalid_offset) +
                    "). It was opened as Latin-1, so accented letters may "
                    "look wrong. Reopen as UTF-8 replaces invalid bytes "
                    "with \uFFFD; saving without edits keeps the bytes as "
                    "they are.");
    } else if (state->replaced_invalid) {
      show_info(InfoKind::Replaced,
                "Invalid UTF-8 bytes were replaced with \u2018\uFFFD\u2019. "
                "Saving will write the replacement characters.");
    } else if (state->virtual_breaks > 0) {
      show_info(InfoKind::LongLines,
                "This file has very long lines. They are shown split into "
                "shorter display lines so editing stays responsive. The "
                "split points are not saved.");
    } else {
      hide_info();
    }
    buf->place_cursor(buf->begin());
    if (state->long_line) {
      force_wrap_off();
    } else {
      maybe_restore_wrap();
    }
    sync_long_line_window();
    update_title();
    update_status();
    update_undo_redo_sensitivity();
    if (gutter_) {
      gutter_->refresh();
    }
    remember_recent(state->path);
  } catch (const std::bad_alloc&) {
    return false;
  }
  return true;
}


void MainWindow::restore_buffer_after_failed_load(
    const Glib::ustring& previous_text, bool previous_modified,
    const std::string& previous_encoding, NewlineStyle previous_newlines) {
  auto buf = buffer();
  const bool heavy =
      buf && buf->get_line_count() > 2000 && !view_parked_;
  if (heavy) {
    park_document_view();
  }
  seeding_ = true;
  try {
    if (buf) {
      buf->begin_not_undoable_action();
      buf->set_text(previous_text);
      buf->end_not_undoable_action();
      buf->set_modified(previous_modified);
    }
  } catch (...) {
    try {
      if (buf) {
        buf->end_not_undoable_action();
      }
    } catch (...) {
    }
  }
  encoding_ = previous_encoding;
  newline_style_ = previous_newlines;
  note_loaded_text(previous_text);
  seeding_ = false;
  long_line_present_ =
      has_long_line(previous_text.data(), previous_text.bytes(), kLongLineChars);
  long_window_line_ = -1;
  long_window_dirty_ = false;
  apply_editor_font_tag();
  sync_long_line_window();
  if (heavy) {
    unpark_document_view();
  }
}

Glib::ustring MainWindow::current_basename() const {
  if (file_path_.empty()) {
    return "Untitled";
  }
  const auto pos = file_path_.find_last_of('/');
  if (pos == std::string::npos) {
    return file_path_;
  }
  return file_path_.substr(pos + 1);
}

void MainWindow::update_title() {
  Glib::ustring title = current_basename();
  if (dirty_) {
    title += " *";
  }
  title += " — Lunduke Edit";
  // The apply percentage lives on the status bar. Mirror it in the
  // title so an external probe can see that the swap has started.
  if (find_scan_.active && find_scan_.kind == FindScan::Kind::ReplaceAll) {
    const Glib::ustring status = status_find_.get_text();
    if (status.find("Replacing") == 0) {
      title = status + " — " + title;
    }
  }
  set_title(title);
}

void MainWindow::set_dirty(bool dirty) {
  dirty_ = dirty;
  update_title();
}

void MainWindow::update_cursor_status() {
  auto buf = buffer();
  if (!buf) {
    return;
  }
  auto iter = buf->get_iter_at_mark(buf->get_insert());
  const int line = logical_line_for_buffer_line(iter.get_line());
  const int col = logical_display_column_at(iter);
  status_pos_.set_text("Ln " + std::to_string(line) + ", Col " +
                       std::to_string(col));
}

void MainWindow::sync_overwrite_status() {
  overwrite_ = text_view_.get_overwrite();
  status_mode_.set_text(overwrite_ ? "Overwrite" : "Insert");
}

void MainWindow::update_bytes_status() {
  if (bytes_frozen_) {
    return;
  }
  status_bytes_.set_text(format_bytes(cached_save_bytes()));
  sync_overwrite_status();
  status_enc_.set_text(encoding_label(encoding_) +
                       ((is_utf16(encoding_) || encoding_ == "UTF-8") && bom_
                            ? " BOM"
                            : ""));
}

void MainWindow::update_status() {
  update_cursor_status();
  update_bytes_status();
}

std::size_t MainWindow::cached_save_bytes() const {
  std::size_t n = 0;
  if (encoding_ == "UTF-8") {
    n = utf8_bytes_ + (bom_ ? 3 : 0);
  } else if (is_utf16(encoding_)) {
    // Two bytes per BMP code point, four bytes per non-BMP surrogate pair,
    // plus the optional 2-byte BOM.
    int chars = 0;
    if (doc_buffer_) {
      chars = doc_buffer_->get_char_count();
    } else if (auto buf = text_view_.get_buffer()) {
      chars = buf->get_char_count();
    }
    n = (static_cast<std::size_t>(std::max(chars, 0)) + non_bmp_chars_) * 2 +
        (bom_ ? 2 : 0);
  } else if (doc_buffer_) {
    // The view shows an empty scratch buffer while a load is parked.
    // The save size is the document's character count.
    const int chars = doc_buffer_->get_char_count();
    if (chars > 0) {
      n = static_cast<std::size_t>(chars);
    }
  } else if (auto buf = text_view_.get_buffer()) {
    const int chars = buf->get_char_count();
    if (chars > 0) {
      n = static_cast<std::size_t>(chars);
    }
  }
  // Each CRLF line adds a CR that the buffer's LF does not store. Mixed
  // files only add that byte for lines that actually use CRLF. A document
  // with no per-line record still follows the single dominant style.
  if (!source_lines_.empty()) {
    const std::size_t unit = is_utf16(encoding_) ? 2 : 1;
    for (const auto& line : source_lines_) {
      if (line.kind == 'c') {
        n += unit;
      } else if (line.kind == 'v' && n >= unit) {
        n -= unit;
      }
    }
    return n;
  }
  if (newline_style_ == NewlineStyle::Crlf) {
    n += newline_count_ * (is_utf16(encoding_) ? 2 : 1);
  }
  return n;
}

void MainWindow::note_loaded_text(const Glib::ustring& text) {
  utf8_bytes_ = text.bytes();
  newline_count_ = count_newlines(text.data(), text.bytes());
  non_bmp_chars_ = count_non_bmp(text.data(), text.bytes());
}

void MainWindow::on_text_inserted(const Gtk::TextBuffer::iterator& pos,
                                  const Glib::ustring& text, int /*bytes*/) {
  if (!accepting_cr_ && text.find('\r') != Glib::ustring::npos) {
    const int offset = pos.get_offset();
    const Glib::ustring cleaned = strip_carriage_returns(text);
    g_signal_stop_emission_by_name(buffer()->gobj(), "insert-text");
    accepting_cr_ = true;
    buffer()->insert(buffer()->get_iter_at_offset(offset), cleaned);
    accepting_cr_ = false;
    return;
  }
  if (long_window_line_ >= 0 &&
      (pos.get_line() == long_window_line_ ||
       (pos.get_line() < long_window_line_ &&
        text.find('\n') != Glib::ustring::npos))) {
    long_window_dirty_ = true;
  }
  track_inserted_endings(pos, text);
  settle_outside_ending_snapshot();
  utf8_bytes_ += text.bytes();
  newline_count_ += count_newlines(text.data(), text.bytes());
  non_bmp_chars_ += count_non_bmp(text.data(), text.bytes());
  // get_chars_in_line walks the whole line. A bulk load already knows
  // whether any line is long; walking it here is what made a multi-megabyte
  // line take minutes.
  if (seeding_) {
    return;
  }
  if (has_long_line(text.data(), text.bytes(), kLongLineChars) ||
      pos.get_chars_in_line() >= kLongLineChars) {
    note_line_length(kLongLineChars);
    if (text_view_.get_wrap_mode() != Gtk::WRAP_NONE) {
      force_wrap_off();
    }
  }
}

void MainWindow::on_text_erased(const Gtk::TextBuffer::iterator& start,
                                const Gtk::TextBuffer::iterator& end) {
  if (long_window_line_ >= 0 &&
      ((start.get_line() <= long_window_line_ &&
        end.get_line() >= long_window_line_) ||
       (start.get_line() < long_window_line_ &&
        start.get_line() != end.get_line()))) {
    long_window_dirty_ = true;
  }
  track_erased_endings(start, end);
  settle_outside_ending_snapshot();
  const Glib::ustring gone = start.get_text(end);
  const std::size_t bytes = gone.bytes();
  const std::size_t newlines = count_newlines(gone.data(), bytes);
  const std::size_t non_bmp = count_non_bmp(gone.data(), bytes);
  utf8_bytes_ = (bytes > utf8_bytes_) ? 0 : utf8_bytes_ - bytes;
  newline_count_ =
      (newlines > newline_count_) ? 0 : newline_count_ - newlines;
  non_bmp_chars_ =
      (non_bmp > non_bmp_chars_) ? 0 : non_bmp_chars_ - non_bmp;
}

void MainWindow::force_wrap_off() {
  if (text_view_.get_wrap_mode() == Gtk::WRAP_NONE &&
      (wrap_item_ == nullptr || !wrap_item_->get_active())) {
    return;
  }
  suppress_wrap_pref_ = true;
  text_view_.set_wrap_mode(Gtk::WRAP_NONE);
  if (wrap_item_ && wrap_item_->get_active()) {
    wrap_item_->set_active(false);
  }
  suppress_wrap_pref_ = false;
}

bool MainWindow::is_empty_untitled() const {
  if (dirty_ || !file_path_.empty()) {
    return false;
  }
  // The view shows a scratch buffer while a load is parked. Emptiness
  // follows the document, which is what Open and drag-and-drop reuse.
  if (doc_buffer_) {
    return doc_buffer_->get_char_count() == 0;
  }
  auto buf = text_view_.get_buffer();
  return buf && buf->get_char_count() == 0;
}

bool MainWindow::on_focus_in_event(GdkEventFocus* event) {
  app_.note_window_focus(this);
  return Gtk::ApplicationWindow::on_focus_in_event(event);
}

void MainWindow::update_undo_redo_sensitivity() {
  if (undo_item_) {
    undo_item_->set_sensitive(can_edit_undo());
  }
  if (redo_item_) {
    redo_item_->set_sensitive(can_edit_redo());
  }
}

void MainWindow::on_buffer_changed() {
  ++buffer_generation_;
  // A bulk load replaces the buffer in slices. Layout, the long-line
  // tag, and the status line run once after that, from commit_loaded_text.
  // A Replace All commit also fires this once per slice. Leaving it
  // connected cleared "Replacing…" and published the half-applied size.
  if (seeding_ || bytes_frozen_) {
    return;
  }
  // Dirty state follows the undo save point (signal_modified_changed),
  // not every change. Undo back to the saved text must clear the marker.
  if (find_highlights_on_) {
    find_highlights_on_ = false;
    clear_find_highlights();
  }
  set_find_count(-1, false);
  update_bytes_status();
  update_cursor_status();
  sync_long_line_window();
  sync_primary_selection();
  if (text_view_.get_wrap_mode() != Gtk::WRAP_NONE) {
    auto buf = buffer();
    if (buf) {
      auto iter = buf->get_iter_at_mark(buf->get_insert());
      if (iter.get_chars_in_line() >= kLongLineChars) {
        force_wrap_off();
      }
    }
  }
  maybe_restore_wrap();
  if (gutter_) {
    gutter_->queue_draw();
  }
}

void MainWindow::on_modified_changed() {
  if (!history_replay_ && !seeding_ && !bytes_frozen_) {
    if (auto buf = buffer(); buf && !buf->get_modified()) {
      save_buffer_ = buf;
    }
  }
  if (bytes_frozen_ || history_replay_) {
    return;
  }
  refresh_dirty_from_buffer();
}

void MainWindow::refresh_dirty_from_buffer() {
  if (seeding_ || bytes_frozen_) {
    return;
  }
  auto buf = buffer();
  const bool text_dirty = buf && buf->get_modified();
  set_dirty(text_dirty || encoding_dirty_ || file_missing_ || file_unreadable_);
}

void MainWindow::refresh_disk_flags() {
  file_missing_ = false;
  file_unreadable_ = false;
  if (file_path_.empty() || !have_file_id_) {
    disk_error_noted_ = false;
    refresh_dirty_from_buffer();
    return;
  }
  const DiskCheck disk =
      file_on_disk(file_path_, file_path_, have_file_id_, file_dev_, file_ino_,
                   file_mtime_sec_, file_mtime_nsec_);
  if (disk.kind == DiskIdentity::Missing) {
    file_missing_ = true;
    last_notice_ = disk.message;
    disk_error_noted_ = false;
  } else if (disk.kind == DiskIdentity::Error) {
    // Remember the strerror for the save question. Do not also open an
    // error dialog; Close would then show the same sentence twice.
    file_unreadable_ = true;
    last_notice_ = disk.message;
  } else {
    disk_error_noted_ = false;
  }
  refresh_dirty_from_buffer();
}

int MainWindow::display_column_at(const Gtk::TextIter& iter) const {
  const int line_off = iter.get_line_offset();
  // A multi-megabyte line must not be walked on every cursor motion.
  // Past the cap, the column is the character index (tabs are not expanded).
  if (line_off > kMaxColumnWalk) {
    return line_off + 1;
  }
  Gtk::TextIter line_start = iter;
  line_start.set_line_offset(0);
  const int tab = std::max(1, tab_width_);
  int col = 0;
  for (auto it = line_start; it.compare(iter) < 0; it.forward_char()) {
    if (it.get_char() == '\t') {
      col += tab - (col % tab);
    } else {
      col += 1;
    }
  }
  return col + 1;
}

bool MainWindow::is_virtual_continuation(int buf_line) const {
  if (virtual_breaks_ == 0 || buf_line <= 0 || source_lines_.empty()) {
    return false;
  }
  const auto prev = static_cast<std::size_t>(buf_line - 1);
  return prev < source_lines_.size() && source_lines_[prev].kind == 'v';
}

int MainWindow::logical_line_for_buffer_line(int buf_line) const {
  if (buf_line <= 0) {
    return 1;
  }
  if (virtual_breaks_ == 0 || source_lines_.empty()) {
    return buf_line + 1;
  }
  const std::size_t limit =
      std::min(static_cast<std::size_t>(buf_line), source_lines_.size());
  int v_before = 0;
  for (std::size_t i = 0; i < limit; ++i) {
    if (source_lines_[i].kind == 'v') {
      ++v_before;
    }
  }
  return std::max(1, (buf_line + 1) - v_before);
}

int MainWindow::logical_line_count() const {
  Glib::RefPtr<const Gtk::TextBuffer> buf =
      doc_buffer_ ? Glib::RefPtr<const Gtk::TextBuffer>(doc_buffer_)
                  : text_view_.get_buffer();
  const int buf_lines = buf ? std::max(1, buf->get_line_count()) : 1;
  if (virtual_breaks_ == 0 || source_lines_.empty()) {
    return buf_lines;
  }
  const std::size_t limit =
      std::min(static_cast<std::size_t>(buf_lines - 1), source_lines_.size());
  int v_count = 0;
  for (std::size_t i = 0; i < limit; ++i) {
    if (source_lines_[i].kind == 'v') {
      ++v_count;
    }
  }
  return std::max(1, buf_lines - v_count);
}

int MainWindow::buffer_line_for_logical_line(int logical_line) const {
  Glib::RefPtr<const Gtk::TextBuffer> buf =
      doc_buffer_ ? Glib::RefPtr<const Gtk::TextBuffer>(doc_buffer_)
                  : text_view_.get_buffer();
  const int buf_lines = buf ? std::max(1, buf->get_line_count()) : 1;
  if (logical_line <= 1) {
    return 0;
  }
  if (virtual_breaks_ == 0 || source_lines_.empty()) {
    return std::min(logical_line - 1, buf_lines - 1);
  }
  int current = 1;
  for (int b = 1; b < buf_lines; ++b) {
    if (!is_virtual_continuation(b)) {
      ++current;
      if (current == logical_line) {
        return b;
      }
    }
  }
  return buf_lines - 1;
}

int MainWindow::logical_display_column_at(const Gtk::TextIter& iter) const {
  const int b = iter.get_line();
  if (virtual_breaks_ == 0 || b <= 0 || !is_virtual_continuation(b)) {
    return display_column_at(iter);
  }
  int start_b = b;
  while (start_b > 0 && is_virtual_continuation(start_b)) {
    --start_b;
  }
  auto buf = iter.get_buffer();
  if (!buf) {
    return display_column_at(iter);
  }
  Gtk::TextIter logical_start = buf->get_iter_at_line(start_b);
  const int v_crossed = b - start_b;
  const int logical_chars =
      iter.get_offset() - logical_start.get_offset() - v_crossed;
  if (logical_chars > kMaxColumnWalk) {
    return std::max(0, logical_chars) + 1;
  }
  const int tab = std::max(1, tab_width_);
  int col = 0;
  for (auto it = logical_start; it.compare(iter) < 0; it.forward_char()) {
    const gunichar ch = it.get_char();
    if (ch == '\n') {
      continue;
    }
    if (ch == '\t') {
      col += tab - (col % tab);
    } else {
      col += 1;
    }
  }
  return col + 1;
}

bool MainWindow::on_text_view_key_press(GdkEventKey* event) {
  if (event == nullptr || long_window_line_ < 0 ||
      text_view_.get_wrap_mode() != Gtk::WRAP_NONE) {
    return false;
  }
  const guint disallowed =
      GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK | GDK_META_MASK;
  if ((event->state & disallowed) != 0) {
    return false;
  }
  const bool is_end =
      event->keyval == GDK_KEY_End || event->keyval == GDK_KEY_KP_End;
  const bool is_home =
      event->keyval == GDK_KEY_Home || event->keyval == GDK_KEY_KP_Home;
  if (!is_end && !is_home) {
    return false;
  }
  auto buf = buffer();
  if (!buf) {
    return false;
  }
  auto cur = buf->get_iter_at_mark(buf->get_insert());
  const int line = cur.get_line();
  if (line != long_window_line_) {
    return false;
  }
  Gtk::TextIter dest = buf->get_iter_at_line(line);
  if (is_end && !dest.ends_line()) {
    dest.forward_to_line_end();
  }
  const bool extend = (event->state & GDK_SHIFT_MASK) != 0;
  if (extend) {
    buf->move_mark(buf->get_insert(), dest);
  } else {
    buf->place_cursor(dest);
  }
  sync_long_line_window();
  text_view_.scroll_to(buf->get_insert());
  update_cursor_status();
  return true;
}

void MainWindow::report_error(const Glib::ustring& primary,
                              const Glib::ustring& secondary) {
  ++error_reports_;
  status_at_last_error_ = status_find_.get_text();
  last_error_primary_ = primary;
  last_error_secondary_ = secondary;
  if (test_mode()) {
    return;
  }
  Gtk::MessageDialog dlg(*this, primary, false, Gtk::MESSAGE_ERROR,
                         Gtk::BUTTONS_OK, true);
  dlg.set_secondary_text(secondary);
  run_window_modal(dlg);
}

void MainWindow::on_cursor_moved(
    const Gtk::TextBuffer::iterator& /*loc*/,
    const Glib::RefPtr<Gtk::TextBuffer::Mark>& mark) {
  // set_text moves the cursor to the end of a just-loaded line. Walking
  // that line for the column, or retagging it, belongs after the load.
  if (seeding_) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  if (mark == buf->get_insert()) {
    update_cursor_status();
    sync_long_line_window();
    if (!view_parked_ && !loading_) {
      note_caret_for_reveal();
    }
  }
  if (mark == buf->get_insert() || mark == buf->get_selection_bound()) {
    sync_primary_selection();
  }
}

bool MainWindow::confirm_discard_or_save(DiscardKind kind) {
  if (kind == DiscardKind::Continue) {
    refresh_disk_flags();
  }
  const bool ask = dirty_ || file_missing_ || file_unreadable_;
  if (kind == DiscardKind::ReloadDisk) {
    if (!dirty_) {
      return true;
    }
  } else if (!ask) {
    return true;
  }

  Glib::ustring primary;
  Glib::ustring secondary;
  int default_response = Gtk::RESPONSE_ACCEPT;
  last_prompt_accept_ = "_Save";
  if (kind == DiscardKind::ReloadDisk) {
    // Don't Save is the focused button. Enter must load the disk copy.
    // Save is still available, and the text says it replaces the file
    // and cancels the reload.
    primary = "Save changes before reloading?";
    secondary =
        "Saving will replace the file on disk and cancel the reload. "
        "Don't Save drops the edits in this window and loads the copy "
        "on disk.";
    default_response = Gtk::RESPONSE_REJECT;
  } else if (file_missing_) {
    primary = "This file was deleted.";
    secondary = "\"" + current_basename() +
                "\" is no longer on disk. Save it again?";
    default_response = Gtk::RESPONSE_ACCEPT;
  } else if (file_unreadable_) {
    primary = "Could not check the file on disk.";
    // One dialog for this failure. The strerror is here, and so is the
    // way out: this path cannot be written, so Save As keeps the text.
    // Enter runs Save As. A plain Save cannot write this path.
    const Glib::ustring why =
        last_notice_.empty() ? Glib::ustring()
                             : Glib::ustring(last_notice_ + "\n");
    secondary = why +
                "This path cannot be written. Use Save As to keep the text.\n"
                "Save the text in this window before continuing?";
    disk_error_noted_ = true;
    default_response = kPromptSaveAs;
    last_prompt_accept_ = "Save _As";
  } else {
    primary = "Save changes before continuing?";
    secondary = "\"" + current_basename() + "\" has unsaved changes.";
    default_response = Gtk::RESPONSE_ACCEPT;
  }
  last_prompt_primary_ = primary;
  last_prompt_secondary_ = secondary;
  last_prompt_default_ = default_response;

  // Tests set this so a modal dialog does not block. Unset in normal use,
  // and compiled out of the production binary.
  const char* choice = nullptr;
#ifdef LUNDUKE_EDIT_TEST_HOOKS
  if (test_discard_choice_) {
    choice = test_discard_choice_(this);
  }
#endif
  if (choice == nullptr) {
    choice = test_discard();
  }
  if (choice != nullptr) {
    if (std::strcmp(choice, "cancel") == 0) {
      return false;
    }
    if (std::strcmp(choice, "discard") == 0) {
      return true;
    }
    if (std::strcmp(choice, "save") == 0) {
      return save_document();
    }
    if (std::strcmp(choice, "save-as") == 0) {
      return save_as_dialog();
    }
  }
  Gtk::MessageDialog dlg(*this, primary, false, Gtk::MESSAGE_QUESTION,
                         Gtk::BUTTONS_NONE, true);
  dlg.set_secondary_text(secondary);
  dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dlg.add_button("_Don't Save", Gtk::RESPONSE_REJECT);
  if (file_unreadable_) {
    dlg.add_button("Save _As", kPromptSaveAs);
  } else {
    dlg.add_button("_Save", Gtk::RESPONSE_ACCEPT);
  }
  dlg.set_default_response(default_response);
  const int resp = run_window_modal(dlg);
  if (resp == Gtk::RESPONSE_CANCEL || resp == Gtk::RESPONSE_DELETE_EVENT) {
    return false;
  }
  if (resp == kPromptSaveAs) {
    return save_as_dialog();
  }
  if (resp == Gtk::RESPONSE_ACCEPT) {
    return save_document();
  }
  return true;
}

void MainWindow::on_new() {
  if (loading_ || find_scan_.active) {
    return;
  }
  if (!confirm_discard_or_save()) {
    return;
  }
  clear_to_new_document();
}

void MainWindow::clear_to_new_document() {
  clear_document_search_pins();
  seeding_ = true;
  auto buf = buffer();
  buf->begin_not_undoable_action();
  clear_find_highlights();
  buf->set_text("");
  buf->end_not_undoable_action();
  buf->set_modified(false);
  drop_swap_history();
  save_buffer_ = buf;
  file_path_.clear();
  encoding_ = "UTF-8";
  saved_encoding_ = "UTF-8";
  reset_document_extras();
  encoding_dirty_ = false;
  newline_style_ = NewlineStyle::Lf;
  saved_newline_style_ = NewlineStyle::Lf;
  source_lines_.clear();
  clear_ending_history();
  loaded_bytes_.clear();
  loaded_text_.clear();
  loaded_bytes_valid_ = false;
  have_file_id_ = false;
  file_missing_ = false;
  file_unreadable_ = false;
  disk_error_noted_ = false;
  note_loaded_text("");
  set_dirty(false);
  seeding_ = false;
  long_line_present_ = false;
  long_window_line_ = -1;
  long_window_dirty_ = false;
  apply_editor_font_tag();
  sync_encoding_radios();
  maybe_restore_wrap();
  update_title();
  update_status();
  update_undo_redo_sensitivity();
}

void MainWindow::on_open() {
  if (loading_ || find_scan_.active) {
    return;
  }
  if (!confirm_discard_or_save()) {
    return;
  }
  Gtk::FileChooserDialog dlg(*this, "Open File",
                             Gtk::FILE_CHOOSER_ACTION_OPEN);
  dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dlg.add_button("_Open", Gtk::RESPONSE_ACCEPT);
  auto filter = Gtk::FileFilter::create();
  filter->set_name("Text files");
  filter->add_mime_type("text/plain");
  filter->add_pattern("*.txt");
  filter->add_pattern("*.md");
  filter->add_pattern("*");
  dlg.add_filter(filter);
  if (run_window_modal(dlg) != Gtk::RESPONSE_ACCEPT) {
    return;
  }
  auto file = dlg.get_file();
  if (!file || !file->is_native() || file->get_path().empty()) {
    report_error("Cannot open this location.",
                 "Only local files can be opened.");
    return;
  }
  open_file(file->get_path(), true);
}

void MainWindow::on_open_recent(const std::string& path) {
  if (loading_ || find_scan_.active) {
    return;
  }
  if (!confirm_discard_or_save()) {
    return;
  }
  open_file(path, true);
}

bool MainWindow::save_to_path(const std::string& path) {
  if (loading_ || find_scan_.active) {
    return false;
  }
  const bool same_loaded =
      !file_path_.empty() && canonical_path(path) == canonical_path(file_path_);
  DiskCheck disk;
  if (same_loaded) {
    disk = file_on_disk(path, file_path_, have_file_id_, file_dev_, file_ino_,
                        file_mtime_sec_, file_mtime_nsec_);
  }
  if (same_loaded && disk.kind == DiskIdentity::Error && !force_replace_) {
    // The close question already explained this. A direct Save says it
    // once. A second Save, or Save chosen from that question, stays quiet
    // and leaves Save As as the way to keep the text.
    last_save_error_ = disk.message +
                       " This path cannot be written. Use Save As to keep the text.";
    file_unreadable_ = true;
    set_dirty(true);
    if (!disk_error_noted_) {
      const auto alive = alive_;
      report_error(
          "This path cannot be written.",
          std::string("Use Save As to keep the text.\n") + disk.message);
      if (!*alive) {
        return false;
      }
      disk_error_noted_ = true;
    }
    return false;
  }
  if (same_loaded && disk.kind == DiskIdentity::Missing) {
    file_missing_ = true;
    set_dirty(true);
  }
  if (disk.kind == DiskIdentity::Changed && !force_replace_) {
    const auto alive = alive_;
    const DiskChangeChoice choice = confirm_file_changed(path);
    if (!*alive || choice == DiskChangeChoice::Cancel) {
      return false;
    }
    if (choice == DiskChangeChoice::Reload) {
      // Don't Save is the default and re-reads the file. Save writes this
      // buffer (force_replace_ skips a second disk dialog) and does not
      // load the copy the user asked to reload. The question says so.
      if (dirty_) {
        force_replace_ = true;
        const bool proceed =
            confirm_discard_or_save(DiscardKind::ReloadDisk);
        if (!*alive) {
          return false;
        }
        force_replace_ = false;
        if (!proceed) {
          return false;
        }
        if (!dirty_) {
          last_notice_ =
              "Reload cancelled. The file on disk was replaced with the "
              "text in this window.";
          return true;
        }
      }
      open_file_body(path);
      return false;
    }
  }
  // A clean buffer whose encoding and newline style still match the load
  // is already the file. Rewriting would drop xattrs and bump mtime.
  // A deleted file is not "already the file": the buffer has to be written
  // back even when the text was not edited.
  // have_file_id_ is false for a new document bound to a path that does
  // not exist yet: its first Save must create the file.
  if (!dirty_ && !file_missing_ && same_loaded && have_file_id_ &&
      disk.kind == DiskIdentity::Unchanged && encoding_ == saved_encoding_ &&
      newline_style_ == saved_newline_style_) {
    remember_recent(path);
    return true;
  }

  auto doc = buffer();
  if (!doc) {
    return false;
  }
  const Glib::ustring text = doc->get_text();
  if (virtual_breaks_ > 0 &&
      static_cast<int>(source_lines_.size()) != doc->get_line_count()) {
    // The per-line record was dropped (for example by a multi-line Replace
    // All), so the display-only breaks can no longer be told apart.
    bool proceed = test_mode();
    if (!test_mode()) {
      Gtk::MessageDialog dlg(*this, "Save with display line breaks?", false,
                             Gtk::MESSAGE_WARNING, Gtk::BUTTONS_NONE, true);
      dlg.set_secondary_text(
          "After the last edit the split points of the very long lines can "
          "no longer be told apart from real line breaks. Saving will write "
          "them as line breaks.");
      dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
      dlg.add_button("_Save Anyway", Gtk::RESPONSE_ACCEPT);
      dlg.set_default_response(Gtk::RESPONSE_CANCEL);
      const auto alive = alive_;
      proceed = run_window_modal(dlg) == Gtk::RESPONSE_ACCEPT;
      if (!*alive) {
        return false;
      }
    }
    if (!proceed) {
      return false;
    }
    virtual_breaks_ = 0;
  }
  std::string out_bytes;
  try {
    const bool unchanged_text =
        loaded_bytes_valid_ && text == loaded_text_ &&
        encoding_ == saved_encoding_;
    if (unchanged_text) {
      out_bytes = loaded_bytes_;
    } else {
      std::string encoded;
      const bool utf16 = is_utf16(encoding_);
      if (encoding_ == "UTF-8" || utf16) {
        encoded.assign(text.data(), text.bytes());
      } else {
        encoded = Glib::convert(text, encoding_, "UTF-8");
      }
      if (source_lines_.empty()) {
        out_bytes = apply_newline_style(encoded, newline_style_);
      } else {
        std::vector<SavedLine> saved;
        saved.reserve(source_lines_.size());
        for (const auto& line : source_lines_) {
          saved.push_back(SavedLine{line.text, line.kind});
        }
        out_bytes = apply_line_endings(encoded, saved, newline_style_);
      }
      if (utf16) {
        // Line endings are applied on UTF-8 first; they are bytes there.
        std::string wide = Glib::convert(out_bytes, encoding_, "UTF-8");
        if (bom_) {
          wide.insert(0, encoding_ == "UTF-16LE" ? std::string("\xFF\xFE", 2)
                                                 : std::string("\xFE\xFF", 2));
        }
        out_bytes.swap(wide);
      } else if (encoding_ == "UTF-8" && bom_) {
        out_bytes.insert(0, "\xEF\xBB\xBF", 3);
      }
    }
  } catch (const Glib::ConvertError& e) {
    report_error("Encoding error while saving.", e.what());
    return false;
  } catch (const std::bad_alloc&) {
    report_error("Not enough memory to save this file.", path);
    return false;
  }

  std::string write_error;
  if (!replace_file_contents(path, out_bytes, write_error)) {
    last_save_error_ = write_error.empty() ? path : write_error;
    report_error("Could not save file.", last_save_error_);
    return false;
  }
  file_path_ = path;
  if (encoding_ == "ISO-8859-1") {
    // Latin-1 has no byte order mark.
    bom_ = false;
  }
  saved_encoding_ = encoding_;
  saved_bom_ = bom_;
  encoding_dirty_ = false;
  saved_newline_style_ = newline_style_;
  loaded_bytes_ = out_bytes;
  loaded_text_ = text;
  loaded_bytes_valid_ = true;
  // A document with display-only breaks keeps its per-line record; the
  // bytes on disk no longer have those breaks. UTF-16 bytes are not
  // scanned as single-byte text either.
  if (virtual_breaks_ == 0 && !is_utf16(encoding_)) {
    std::string scan = out_bytes;
    if (encoding_ == "UTF-8" && bom_ && scan.size() >= 3 &&
        static_cast<unsigned char>(scan[0]) == 0xEF &&
        static_cast<unsigned char>(scan[1]) == 0xBB &&
        static_cast<unsigned char>(scan[2]) == 0xBF) {
      scan.erase(0, 3);
    }
    std::vector<char> kinds;
    normalize_newlines(scan, kinds);
    remember_source_lines(text, kinds);
  } else if (source_lines_.empty()) {
    std::string scan(text.data(), text.bytes());
    std::vector<char> kinds;
    normalize_newlines(scan, kinds);
    remember_source_lines(text, kinds);
  }
  remember_file_identity(path);
  file_missing_ = false;
  file_unreadable_ = false;
  disk_error_noted_ = false;
  // Records an undo save point so undo/redo back to this text clears
  // the buffer's modified flag.
  buffer()->set_modified(false);
  set_dirty(false);
  // The bytes on disk now match the chosen encoding, so the note that the
  // file was read as Latin-1 no longer describes it.
  latin1_fallback_ = false;
  if (info_kind_ == InfoKind::InvalidUtf8 || info_kind_ == InfoKind::SaveHint) {
    hide_info();
  }
  update_status();
  remember_recent(path);
  return true;
}

bool MainWindow::save_document() {
  if (file_path_.empty()) {
    return save_as_dialog();
  }
  return save_to_path(file_path_);
}

void MainWindow::on_save() {
  if (loading_ || find_scan_.active) {
    return;
  }
  save_document();
}

bool MainWindow::save_as_dialog() {
  if (const char* hook = test_save_as()) {
    if (std::strcmp(hook, "cancel") == 0) {
      return false;
    }
    if (hook[0] != '\0') {
      return save_to_path(hook);
    }
  }
  Gtk::FileChooserDialog dlg(*this, "Save As",
                             Gtk::FILE_CHOOSER_ACTION_SAVE);
  dlg.set_do_overwrite_confirmation(true);
  dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dlg.add_button("_Save", Gtk::RESPONSE_ACCEPT);
  auto filter = Gtk::FileFilter::create();
  filter->set_name("Text files");
  filter->add_mime_type("text/plain");
  filter->add_pattern("*.txt");
  filter->add_pattern("*.md");
  filter->add_pattern("*");
  dlg.add_filter(filter);
  if (!file_path_.empty()) {
    dlg.set_filename(file_path_);
  } else {
    dlg.set_current_name("Untitled.txt");
  }
  const auto alive = alive_;
  if (run_window_modal(dlg) != Gtk::RESPONSE_ACCEPT) {
    return false;
  }
  if (!*alive) {
    return false;
  }
  auto file = dlg.get_file();
  if (!file || !file->is_native() || file->get_path().empty()) {
    report_error("Cannot save to this location.",
                 "Only local files can be saved.");
    return false;
  }
  return save_to_path(ensure_save_as_path(file->get_path()));
}

void MainWindow::on_save_as() {
  if (loading_ || find_scan_.active) {
    return;
  }
  save_as_dialog();
}

void MainWindow::on_close() { on_delete_event(nullptr); }

void MainWindow::on_exit() {
  // hide() leaves the process registered as org.lunduke.LundukeEdit.
  app_.request_quit();
}

bool MainWindow::on_delete_event(GdkEventAny* /*event*/) {
  // Reject closing the window while a modal dialog owned by this window is
  // running on the stack so the window cannot be freed beneath the modal.
  if (modal_depth_ > 0) {
    return true;
  }
  // Closing during a load cancels the read and finishes the close after
  // the loader returns, so this window is not freed mid-open.
  if (loading_ && load_) {
    load_->cancel = true;
    load_->close_after = true;
    if (load_->cancellable) {
      load_->cancellable->cancel();
    }
    return true;
  }
  if (!confirm_discard_or_save()) {
    // Keep the window. GTK must not hide or destroy it.
    return true;
  }
  // Hide, then the application deletes the C++ window after this returns.
  hide();
  return true;
}

bool MainWindow::on_key_press_event(GdkEventKey* event) {
  if (event != nullptr && event->keyval == GDK_KEY_Escape &&
      find_scan_.active && find_scan_.kind == FindScan::Kind::ReplaceAll) {
    cancel_find_scan();
    return true;
  }
  if (loading_ && load_ && event != nullptr && event->keyval == GDK_KEY_Escape) {
    load_->cancel = true;
    if (load_->cancellable) {
      load_->cancellable->cancel();
    }
#ifdef LUNDUKE_EDIT_TEST_HOOKS
    // The argv-open child can exit as soon as this window is destroyed,
    // which is before its poll of the window list. Say so here.
    if (g_getenv("LUNDUKE_EDIT_TEST_ARGV_ESCAPE") != nullptr) {
      g_print("ARGV_CANCELLED\n");
      fflush(stdout);
    }
#endif
    return true;
  }
  if (unmodified_insert_key(event)) {
    // X11 auto-repeat delivers a synthetic release+press with one timestamp.
    // The release handler marks the following press so it does not toggle.
    if (swallow_insert_repeat_) {
      swallow_insert_repeat_ = false;
      return true;
    }
    text_view_.set_overwrite(!text_view_.get_overwrite());
    sync_overwrite_status();
    return true;
  }
  return Gtk::ApplicationWindow::on_key_press_event(event);
}

bool MainWindow::on_key_release_event(GdkEventKey* event) {
  if (unmodified_insert_key(event) && insert_release_is_autorepeat(event)) {
    swallow_insert_repeat_ = true;
    return true;
  }
  swallow_insert_repeat_ = false;
  return Gtk::ApplicationWindow::on_key_release_event(event);
}

bool MainWindow::can_edit_undo() {
  auto buf = buffer();
  return (buf && buf->can_undo()) || !hist_undo_.empty();
}

bool MainWindow::can_edit_redo() {
  auto buf = buffer();
  return (buf && buf->can_redo()) || !hist_redo_.empty();
}

void MainWindow::drop_redo_generations() {
  hist_redo_.clear();
}

void MainWindow::drop_swap_history() {
  hist_undo_.clear();
  hist_redo_.clear();
  discard_staged_replace();
}

void MainWindow::discard_staged_replace() {
  staged_replace_ = DocGeneration{};
  staged_replace_ready_ = false;
}

void MainWindow::abandon_staged_replace() {
  if (staged_replace_ready_) {
    if (staged_replace_.had_lines) {
      apply_ending_kinds(staged_replace_.kinds);
    } else {
      source_lines_.clear();
    }
    ending_undo_ = std::move(staged_replace_.ending_undo);
    ending_redo_ = std::move(staged_replace_.ending_redo);
    utf8_bytes_ = staged_replace_.utf8_bytes;
    newline_count_ = staged_replace_.newline_count;
    non_bmp_chars_ = staged_replace_.non_bmp_chars;
    long_line_present_ = staged_replace_.long_line;
    virtual_breaks_ = staged_replace_.virtual_breaks;
    ending_restore_ = false;
    have_pending_kinds_ = false;
  }
  discard_staged_replace();
}

void MainWindow::stage_replace_undo() {
  staged_replace_ = DocGeneration{};
  staged_replace_.utf8_bytes = utf8_bytes_;
  staged_replace_.newline_count = newline_count_;
  staged_replace_.non_bmp_chars = non_bmp_chars_;
  staged_replace_.had_lines = !source_lines_.empty();
  staged_replace_.long_line = long_line_present_;
  staged_replace_.virtual_breaks = virtual_breaks_;
  if (staged_replace_.had_lines) {
    staged_replace_.kinds = ending_kinds();
  }
  staged_replace_.ending_undo = ending_undo_;
  staged_replace_.ending_redo = ending_redo_;
  staged_replace_ready_ = true;
}

void MainWindow::remember_replace_undo(const Glib::RefPtr<Gsv::Buffer>& previous) {
  if (!staged_replace_ready_ || !previous) {
    return;
  }
  discard_gtk_redo(previous);
  drop_redo_generations();
  staged_replace_.buffer = previous;
  if (hist_undo_.size() >= 100) {
    hist_undo_.erase(hist_undo_.begin());
  }
  hist_undo_.push_back(std::move(staged_replace_));
  staged_replace_ = DocGeneration{};
  staged_replace_ready_ = false;
}

MainWindow::DocGeneration MainWindow::capture_generation() {
  DocGeneration frame;
  frame.buffer = doc_buffer_;
  frame.utf8_bytes = utf8_bytes_;
  frame.newline_count = newline_count_;
  frame.non_bmp_chars = non_bmp_chars_;
  frame.had_lines = !source_lines_.empty();
  frame.long_line = long_line_present_;
  frame.virtual_breaks = virtual_breaks_;
  if (frame.had_lines) {
    frame.kinds = ending_kinds();
  }
  frame.ending_undo = ending_undo_;
  frame.ending_redo = ending_redo_;
  return frame;
}

void MainWindow::install_generation(DocGeneration& frame) {
  if (frame.had_lines) {
    apply_ending_kinds(frame.kinds);
  } else {
    source_lines_.clear();
  }
  ending_undo_ = std::move(frame.ending_undo);
  ending_redo_ = std::move(frame.ending_redo);
  utf8_bytes_ = frame.utf8_bytes;
  newline_count_ = frame.newline_count;
  non_bmp_chars_ = frame.non_bmp_chars;
  long_line_present_ = frame.long_line;
  virtual_breaks_ = frame.virtual_breaks;
  if (long_line_present_) {
    force_wrap_off();
  }
}

void MainWindow::finish_history_step() {
  history_replay_ = false;
  if (auto live = buffer()) {
    if (live != save_buffer_ && !live->get_modified()) {
      history_replay_ = true;
      live->set_modified(true);
      history_replay_ = false;
    }
  }
  refresh_dirty_from_buffer();
  update_undo_redo_sensitivity();
  update_status();
  // Undo/redo can bring back or drop 'v' display breaks, which changes
  // which rows the gutter numbers.
  if (gutter_) {
    gutter_->queue_draw();
  }
}

void MainWindow::swap_generations(std::vector<DocGeneration>& from,
                                  std::vector<DocGeneration>& onto) {
  if (from.empty() || !from.back().buffer) {
    return;
  }
  auto outgoing = capture_generation();
  DocGeneration incoming = std::move(from.back());
  from.pop_back();
  const bool heavy =
      (outgoing.buffer && outgoing.buffer->get_char_count() > 4000) ||
      (incoming.buffer && incoming.buffer->get_char_count() > 4000);
  if (heavy && !view_parked_) {
    park_document_view();
  }
  history_replay_ = true;
  seeding_ = true;
  if (incoming.buffer) {
    incoming.buffer->set_highlight_syntax(false);
    incoming.buffer->set_highlight_matching_brackets(false);
  }
  suspend_source_features();
  onto.push_back(std::move(outgoing));
  adopt_document_buffer(incoming.buffer);
  install_generation(incoming);
  clear_find_highlights();
  find_highlights_on_ = false;
  seeding_ = false;
  if (view_parked_) {
    unpark_document_view();
  }
  if (source_feature_idle_.empty()) {
    source_feature_idle_ = Glib::signal_idle().connect([this]() {
      restore_source_features();
      return false;
    });
  }
  finish_history_step();
}

void MainWindow::on_undo() {
  if (loading_ || find_scan_.active) {
    return;
  }
  auto buf = buffer();
  if (buf && buf->can_undo()) {
    history_replay_ = true;
    buf->undo();
    finish_history_step();
    return;
  }
  if (!hist_undo_.empty()) {
    swap_generations(hist_undo_, hist_redo_);
  }
}

void MainWindow::on_redo() {
  if (loading_ || find_scan_.active) {
    return;
  }
  auto buf = buffer();
  if (buf && buf->can_redo()) {
    history_replay_ = true;
    buf->redo();
    finish_history_step();
    return;
  }
  if (!hist_redo_.empty()) {
    swap_generations(hist_redo_, hist_undo_);
  }
}

std::string MainWindow::extract_logical_range(
    const Glib::RefPtr<Gsv::Buffer>& buf, const Gtk::TextIter& start,
    const Gtk::TextIter& end) const {
  if (!buf || start == end) {
    return {};
  }
  Gtk::TextIter a = start;
  Gtk::TextIter b = end;
  if (a.compare(b) > 0) {
    std::swap(a, b);
  }
  // Include characters hidden by long_hidden_tag_ so Copy/Cut on windowed
  // long lines never silently drops text outside the 4096-char cursor window.
  const Glib::ustring raw = buf->get_text(a, b, true);
  if (virtual_breaks_ == 0 ||
      static_cast<int>(source_lines_.size()) != buf->get_line_count()) {
    return raw.raw();
  }
  const std::string& bytes = raw.raw();
  std::string out;
  out.reserve(bytes.size());
  int line = a.get_line();
  std::size_t pos = 0;
  while (pos < bytes.size()) {
    const std::size_t nl = bytes.find('\n', pos);
    if (nl == std::string::npos) {
      out.append(bytes, pos, bytes.size() - pos);
      break;
    }
    out.append(bytes, pos, nl - pos);
    const bool is_virtual =
        line >= 0 && static_cast<std::size_t>(line) < source_lines_.size() &&
        source_lines_[static_cast<std::size_t>(line)].kind == 'v';
    if (!is_virtual) {
      out.push_back('\n');
    }
    ++line;
    pos = nl + 1;
  }
  return out;
}

void MainWindow::on_cut() {
  if (loading_ || find_scan_.active) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  Gtk::TextIter sel_start;
  Gtk::TextIter sel_end;
  if (!buf->get_selection_bounds(sel_start, sel_end)) {
    return;
  }
  const std::string text = extract_logical_range(buf, sel_start, sel_end);
  if (auto clip = Gtk::Clipboard::get()) {
    clip->set_text(text);
  }
  if (text_view_.get_editable()) {
    buf->begin_user_action();
    buf->erase(sel_start, sel_end);
    buf->end_user_action();
  }
  update_undo_redo_sensitivity();
}

void MainWindow::on_copy() {
  if (loading_) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  Gtk::TextIter sel_start;
  Gtk::TextIter sel_end;
  if (!buf->get_selection_bounds(sel_start, sel_end)) {
    return;
  }
  const std::string text = extract_logical_range(buf, sel_start, sel_end);
  if (auto clip = Gtk::Clipboard::get()) {
    clip->set_text(text);
  }
}

void MainWindow::handle_copy_clipboard(GtkTextView* view) {
  g_signal_stop_emission_by_name(view, "copy-clipboard");
  on_copy();
}

void MainWindow::handle_cut_clipboard(GtkTextView* view) {
  g_signal_stop_emission_by_name(view, "cut-clipboard");
  on_cut();
}

void MainWindow::handle_drag_data_get(GtkWidget* widget,
                                      GdkDragContext* /*context*/,
                                      GtkSelectionData* selection_data,
                                      guint /*info*/, guint /*time*/) {
  if (!selection_data) {
    return;
  }
  GdkAtom target = gtk_selection_data_get_target(selection_data);
  if (!gtk_targets_include_text(&target, 1)) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  Gtk::TextIter sel_a;
  Gtk::TextIter sel_b;
  if (!buf->get_selection_bounds(sel_a, sel_b) || sel_a == sel_b) {
    return;
  }
  const std::string text = extract_logical_range(buf, sel_a, sel_b);
  gtk_selection_data_set_text(selection_data, text.data(),
                              static_cast<gint>(text.size()));
  if (widget && g_signal_get_invocation_hint(widget) != nullptr) {
    g_signal_stop_emission_by_name(widget, "drag-data-get");
  }
}

void MainWindow::restore_primary_clipboard_for_view() {
  if (!primary_detached_buf_) {
    return;
  }
  if (text_view_.get_realized()) {
    GtkClipboard* primary = gtk_widget_get_clipboard(
        GTK_WIDGET(text_view_.gobj()), GDK_SELECTION_PRIMARY);
    if (primary) {
      gtk_text_buffer_add_selection_clipboard(
          GTK_TEXT_BUFFER(primary_detached_buf_->gobj()), primary);
    }
  }
  primary_detached_buf_.reset();
}

void MainWindow::release_primary_clipboard() {
  if (!primary_owner_) {
    return;
  }
  PrimaryOwner* old = primary_owner_;
  old->window = nullptr;
  primary_owner_ = nullptr;
  if (text_view_.get_realized()) {
    GtkClipboard* primary = gtk_widget_get_clipboard(
        GTK_WIDGET(text_view_.gobj()), GDK_SELECTION_PRIMARY);
    if (primary) {
      gtk_clipboard_clear(primary);
    }
  }
}

void MainWindow::sync_primary_selection() {
  if (seeding_ || view_parked_ || loading_ || !text_view_.get_realized()) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  GtkClipboard* primary = gtk_widget_get_clipboard(
      GTK_WIDGET(text_view_.gobj()), GDK_SELECTION_PRIMARY);
  if (!primary) {
    return;
  }
  Gtk::TextIter sel_a;
  Gtk::TextIter sel_b;
  const bool had_sel =
      buf->get_selection_bounds(sel_a, sel_b) && sel_a != sel_b;
  // Detach GtkTextBuffer's built-in PRIMARY handler only when it currently
  // owns PRIMARY (guaranteeing it is registered and avoiding Gtk-CRITICAL).
  // Removing the selection clipboard may clear the buffer's selection via
  // GtkTextBuffer's clear callback, so restore the exact selection afterward.
  if (gtk_clipboard_get_owner(primary) == G_OBJECT(buf->gobj())) {
    const int ins_off = buf->get_iter_at_mark(buf->get_insert()).get_offset();
    const int bnd_off =
        buf->get_iter_at_mark(buf->get_selection_bound()).get_offset();
    gtk_text_buffer_remove_selection_clipboard(GTK_TEXT_BUFFER(buf->gobj()),
                                               primary);
    primary_detached_buf_ = buf;
    if (had_sel && ins_off != bnd_off && !buf->get_has_selection()) {
      const bool prev_seeding = seeding_;
      seeding_ = true;
      buf->select_range(buf->get_iter_at_offset(ins_off),
                        buf->get_iter_at_offset(bnd_off));
      seeding_ = prev_seeding;
    }
  }
  const bool has_sel =
      buf->get_selection_bounds(sel_a, sel_b) && sel_a != sel_b;
  if (!has_sel) {
    release_primary_clipboard();
    return;
  }
  if (primary_owner_) {
    return;
  }
  auto* owner = new PrimaryOwner{this};
  GtkTargetList* list = gtk_target_list_new(nullptr, 0);
  gtk_target_list_add_text_targets(list, 0);
  gint n_targets = 0;
  GtkTargetEntry* targets = gtk_target_table_new_from_list(list, &n_targets);
  gtk_target_list_unref(list);

  auto get_cb = [](GtkClipboard* /*clip*/, GtkSelectionData* selection_data,
                   guint /*info*/, gpointer user_data) {
    auto* o = static_cast<PrimaryOwner*>(user_data);
    if (!o || !o->window) {
      return;
    }
    MainWindow* self = o->window;
    auto b = self->buffer();
    if (!b) {
      return;
    }
    Gtk::TextIter a;
    Gtk::TextIter e;
    if (!b->get_selection_bounds(a, e) || a == e) {
      return;
    }
    const std::string text = self->extract_logical_range(b, a, e);
    gtk_selection_data_set_text(selection_data, text.data(),
                                static_cast<gint>(text.size()));
  };
  auto clear_cb = [](GtkClipboard* /*clip*/, gpointer user_data) {
    auto* o = static_cast<PrimaryOwner*>(user_data);
    if (!o) {
      return;
    }
    MainWindow* self = o->window;
    if (self && self->primary_owner_ == o) {
      self->primary_owner_ = nullptr;
      if (!self->seeding_ && !self->view_parked_ && !self->loading_) {
        if (auto b = self->buffer()) {
          if (b->get_has_selection()) {
            b->place_cursor(b->get_iter_at_mark(b->get_insert()));
          }
        }
      }
    }
    delete o;
  };

  if (gtk_clipboard_set_with_data(primary, targets,
                                  static_cast<guint>(n_targets), get_cb,
                                  clear_cb, owner)) {
    primary_owner_ = owner;
  } else {
    delete owner;
  }
  gtk_target_table_free(targets, n_targets);
}

bool MainWindow::read_clipboard_text(const Glib::RefPtr<Gtk::Clipboard>& clip,
                                     Glib::ustring& out) {
  out.clear();
  if (!clip) {
    return true;
  }
  const std::size_t cap = max_paste_bytes();
  try {
    // SelectionData length is checked before any Glib::ustring is built, so a
    // rejected paste does not allocate a second copy of the clipboard.
    Gtk::SelectionData data = clip->wait_for_contents("UTF8_STRING");
    if (data.get_length() <= 0) {
      data = clip->wait_for_contents("STRING");
    }
    const int len = data.get_length();
    if (len <= 0 || data.get_data() == nullptr) {
      return true;
    }
    if (static_cast<std::size_t>(len) > cap) {
      report_error("Paste is too large.",
                   "A single paste is limited to " + format_bytes(cap) + ".");
      return false;
    }
    const char* bytes = reinterpret_cast<const char*>(data.get_data());
    if (g_utf8_validate(bytes, len, nullptr)) {
      out = Glib::ustring(bytes, bytes + len);
    } else {
      out = Glib::convert(std::string(bytes, bytes + len), "UTF-8",
                          "ISO-8859-1");
    }
    return true;
  } catch (const std::bad_alloc&) {
    report_error("Paste is too large.",
                 "A single paste is limited to " + format_bytes(cap) + ".");
    return false;
  } catch (const Glib::ConvertError& e) {
    report_error("Could not paste.", e.what());
    return false;
  }
}

bool MainWindow::clipboard_paste_allowed() {
  Glib::ustring text;
  return read_clipboard_text(Gtk::Clipboard::get(), text);
}

void MainWindow::insert_pasted_text(const Glib::ustring& text) {
  if (text.empty()) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  buf->begin_user_action();
  if (buf->get_has_selection()) {
    buf->erase_selection(true, text_view_.get_editable());
  }
  buf->insert_at_cursor(text);
  buf->end_user_action();
  update_undo_redo_sensitivity();
}

void MainWindow::insert_primary_paste(const Glib::ustring& text,
                                     GdkEventButton* event) {
  if (text.empty() || event == nullptr) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  int x = static_cast<int>(event->x);
  int y = static_cast<int>(event->y);
  int bx = x;
  int by = y;
  GdkWindow* text_win = gtk_text_view_get_window(GTK_TEXT_VIEW(text_view_.gobj()),
                                                 GTK_TEXT_WINDOW_TEXT);
  if (text_win != nullptr && event->window == text_win) {
    text_view_.window_to_buffer_coords(Gtk::TEXT_WINDOW_TEXT, x, y, bx, by);
  } else if (event->window != nullptr) {
    text_view_.window_to_buffer_coords(Gtk::TEXT_WINDOW_WIDGET, x, y, bx, by);
  }
  Gtk::TextIter where;
  text_view_.get_iter_at_location(where, bx, by);

  bool inside = false;
  Gtk::TextIter sel_a, sel_b;
  const bool have_sel =
      buf->get_selection_bounds(sel_a, sel_b) && sel_a != sel_b;
  int sel_start = 0;
  int sel_end = 0;
  if (have_sel) {
    sel_start = sel_a.get_offset();
    sel_end = sel_b.get_offset();
    inside = where.compare(sel_a) > 0 && where.compare(sel_b) < 0;
  }
  const int insert_at = where.get_offset();
  const int added = static_cast<int>(text.length());

  buf->begin_user_action();
  if (inside) {
    // A click inside the selection replaces it. A click outside leaves the
    // selection in place and inserts at the pointer.
    buf->erase_selection(true, text_view_.get_editable());
    buf->insert_at_cursor(text);
  } else {
    buf->insert(where, text);
    // insert() moves the cursor to the pasted text and drops the highlight.
    // Put the selection back on the original span.
    if (have_sel) {
      int a = sel_start;
      int b = sel_end;
      if (insert_at <= sel_start) {
        a += added;
        b += added;
      }
      buf->select_range(buf->get_iter_at_offset(a), buf->get_iter_at_offset(b));
    }
  }
  buf->end_user_action();
  update_undo_redo_sensitivity();
}

void MainWindow::handle_paste_clipboard(GtkTextView* view) {
  // Stop the default handler. It would fetch the clipboard again, so a
  // clipboard owner could swap in a larger payload after the size check.
  g_signal_stop_emission_by_name(view, "paste-clipboard");
  if (loading_ || find_scan_.active) {
    return;
  }
  const auto alive = alive_;
  auto& app = app_;
  app.push_reentry();
  Glib::ustring text;
  const bool ok = read_clipboard_text(Gtk::Clipboard::get(), text);
  if (*alive && ok && !loading_ && !find_scan_.active) {
    insert_pasted_text(text);
  }
  app.pop_reentry();
}

bool MainWindow::on_text_button_press(GdkEventButton* event) {
  if (event == nullptr || event->button != 2) {
    return false;
  }
  // A double-click is press, release, press, 2BUTTON_PRESS, release.
  // A triple-click adds another press and 3BUTTON_PRESS. Only the first
  // press inserts. Later presses in the same gesture do not, including a
  // third press that is still within the double-click time of the second.
  if (event->type != GDK_BUTTON_PRESS) {
    return true;
  }
  guint double_time = 400;
  if (auto settings = Gtk::Settings::get_default()) {
    const int configured = settings->property_gtk_double_click_time();
    if (configured > 0) {
      double_time = static_cast<guint>(configured);
    }
  }
  const bool same_gesture = last_middle_paste_time_ != 0 && event->time != 0 &&
                            event->time - last_middle_paste_time_ <= double_time;
  // Remember this press even when it does not insert, so the next press
  // in a triple-click is measured from it. Time 0 is the test seam that
  // pastes on every press.
  if (event->time != 0) {
    last_middle_paste_time_ = event->time;
  }
  if (same_gesture || loading_ || find_scan_.active) {
    return true;
  }
  // GTK pastes the primary selection on middle-button press, at the click.
  // Consume the press so that gesture does not run, then insert once at the
  // pointer after the size check.
  const auto alive = alive_;
  auto& app = app_;
  app.push_reentry();
  Glib::ustring text;
  const bool ok = read_clipboard_text(
      Gtk::Clipboard::get(GDK_SELECTION_PRIMARY), text);
  if (*alive && ok && !loading_ && !find_scan_.active) {
    insert_primary_paste(text, event);
  }
  app.pop_reentry();
  return true;
}

bool MainWindow::on_text_button_release(GdkEventButton* event) {
  // The paste already happened on press. Swallow the release so a second
  // handler cannot insert again.
  if (event == nullptr || event->button != 2) {
    return false;
  }
  return true;
}

namespace {

bool selection_is_uri_list(const Gtk::SelectionData& data) {
  if (data.get_length() <= 0) {
    return false;
  }
  if (data.targets_include_uri()) {
    return true;
  }
  const std::string type = data.get_data_type();
  return type == "text/uri-list";
}

}  // namespace

std::vector<Glib::ustring> MainWindow::parse_uri_list_fallback(const char* raw,
                                                               int len) {
  std::vector<Glib::ustring> uris;
  if (raw == nullptr || len <= 0) {
    return uris;
  }
  std::string text(raw, static_cast<std::size_t>(len));
  std::size_t pos = 0;
  while (pos < text.size()) {
    std::size_t end = text.find_first_of("\r\n", pos);
    if (end == std::string::npos) {
      end = text.size();
    }
    if (end > pos && text[pos] != '#') {
      uris.emplace_back(text.substr(pos, end - pos));
    }
    pos = end + 1;
  }
  return uris;
}

void MainWindow::open_dropped_uris(const std::vector<Glib::ustring>& uris) {
  if (dropping_uris_ || uris.empty() || loading_ || find_scan_.active) {
    return;
  }
  const auto alive = alive_;
  auto& app = app_;
  dropping_uris_ = true;
  struct Clear {
    std::shared_ptr<bool> alive;
    bool* flag;
    ~Clear() {
      if (*alive) {
        *flag = false;
      }
    }
  } clear{alive, &dropping_uris_};

  std::vector<std::string> paths;
  bool remote = false;
  for (const auto& uri : uris) {
    auto file = Gio::File::create_for_uri(uri);
    if (!file || !file->is_native() || file->get_path().empty()) {
      remote = true;
      continue;
    }
    paths.push_back(file->get_path());
  }
  if (remote) {
    report_error("Cannot open this location.", "Only local files can be opened.");
    if (!*alive) {
      return;
    }
  }
  if (paths.empty()) {
    return;
  }
  if (!confirm_discard_or_save() || !*alive) {
    return;
  }
  open_file(paths.front(), true);
  if (!*alive) {
    return;
  }
  if (paths.size() > 1) {
    app.open_documents(
        std::vector<std::string>(paths.begin() + 1, paths.end()));
  }
}

bool MainWindow::handle_internal_buffer_drop(MainWindow* src_win, int x, int y,
                                             bool is_move) {
  if (src_win == nullptr || !text_view_.get_editable()) {
    return false;
  }
  auto src_buf = src_win->buffer();
  auto dst_buf = buffer();
  if (!src_buf || !dst_buf) {
    return false;
  }
  Gtk::TextIter sel_a;
  Gtk::TextIter sel_b;
  if (!src_buf->get_selection_bounds(sel_a, sel_b) || sel_a == sel_b) {
    return false;
  }
  int bx = 0;
  int by = 0;
  text_view_.window_to_buffer_coords(Gtk::TEXT_WINDOW_WIDGET, x, y, bx, by);
  Gtk::TextIter drop_iter;
  int trailing = 0;
  text_view_.get_iter_at_position(drop_iter, trailing, bx, by);
  if (trailing > 0) {
    drop_iter.forward_char();
  }
  const bool same_view = (src_win == this);
  if (same_view && is_move && drop_iter.compare(sel_a) >= 0 &&
      drop_iter.compare(sel_b) <= 0) {
    return false;
  }
  const std::string text =
      src_win->extract_logical_range(src_buf, sel_a, sel_b);
  if (text.size() > max_paste_bytes()) {
    report_error("Paste is too large.",
                 "A single paste is limited to " +
                     format_bytes(max_paste_bytes()) + ".");
    return false;
  }
  if (same_view) {
    auto drop_mark = dst_buf->create_mark(drop_iter, true);
    dst_buf->begin_user_action();
    if (is_move) {
      dst_buf->erase(sel_a, sel_b);
    }
    auto ins = dst_buf->get_iter_at_mark(drop_mark);
    const int ins_off = ins.get_offset();
    auto end_it = dst_buf->insert(ins, text);
    dst_buf->select_range(dst_buf->get_iter_at_offset(ins_off), end_it);
    dst_buf->end_user_action();
    dst_buf->delete_mark(drop_mark);
  } else {
    dst_buf->begin_user_action();
    const int ins_off = drop_iter.get_offset();
    auto end_it = dst_buf->insert(drop_iter, text);
    dst_buf->select_range(dst_buf->get_iter_at_offset(ins_off), end_it);
    dst_buf->end_user_action();
  }
  sync_long_line_window();
  update_status();
  return true;
}

void MainWindow::on_drag_data_received(
    const Glib::RefPtr<Gdk::DragContext>& context, int x, int y,
    const Gtk::SelectionData& data, guint /*info*/, guint time) {
#ifdef LUNDUKE_EDIT_TEST_HOOKS
  if (g_getenv("LUNDUKE_EDIT_TEST_DND_CHILD") != nullptr) {
    g_print("DND_RECEIVED view type=%s len=%d\n", data.get_data_type().c_str(),
            data.get_length());
    fflush(stdout);
  }
#endif
  if (loading_ || find_scan_.active) {
    g_signal_stop_emission_by_name(text_view_.gobj(), "drag-data-received");
    if (context && gdk_drag_context_get_protocol(context->gobj()) !=
                       GDK_DRAG_PROTO_NONE) {
      context->drag_finish(false, false, time);
    }
    return;
  }
  if (selection_is_uri_list(data)) {
    g_signal_stop_emission_by_name(text_view_.gobj(), "drag-data-received");
    if (context && gdk_drag_context_get_protocol(context->gobj()) !=
                       GDK_DRAG_PROTO_NONE) {
      context->drag_finish(true, false, time);
    }
    open_dropped_uris(data.get_uris());
    return;
  }
  if (data.get_target() == "GTK_TEXT_BUFFER_CONTENTS") {
    GtkWidget* src_widget =
        context ? gtk_drag_get_source_widget(context->gobj()) : nullptr;
    auto* src_win =
        src_widget
            ? static_cast<MainWindow*>(
                  g_object_get_data(G_OBJECT(src_widget), "lunduke-main-window"))
            : nullptr;
    if (src_win != nullptr &&
        (src_win->virtual_breaks_ > 0 || src_win->long_window_line_ >= 0)) {
      g_signal_stop_emission_by_name(text_view_.gobj(), "drag-data-received");
      auto finish = [&](bool ok, bool del) {
        if (context && gdk_drag_context_get_protocol(context->gobj()) !=
                           GDK_DRAG_PROTO_NONE) {
          context->drag_finish(ok, del, time);
        }
      };
      const bool is_move =
          context && (context->get_selected_action() == Gdk::ACTION_MOVE);
      const bool ok = handle_internal_buffer_drop(src_win, x, y, is_move);
      finish(ok, ok && is_move && src_win != this);
      return;
    }
  }
  const int len = data.get_length();
  if (len > 0 && static_cast<std::size_t>(len) > max_paste_bytes()) {
    g_signal_stop_emission_by_name(text_view_.gobj(), "drag-data-received");
    report_error("Paste is too large.",
                 "A single paste is limited to " +
                     format_bytes(max_paste_bytes()) + ".");
  }
}

void MainWindow::on_window_drag_data_received(
    const Glib::RefPtr<Gdk::DragContext>& context, int /*x*/, int /*y*/,
    const Gtk::SelectionData& data, guint /*info*/, guint time) {
#ifdef LUNDUKE_EDIT_TEST_HOOKS
  if (g_getenv("LUNDUKE_EDIT_TEST_DND_CHILD") != nullptr) {
    g_print("DND_RECEIVED window type=%s len=%d\n",
            data.get_data_type().c_str(), data.get_length());
    fflush(stdout);
  }
#endif
  if (!selection_is_uri_list(data)) {
    return;
  }
  g_signal_stop_emission_by_name(gobj(), "drag-data-received");
  if (loading_ || find_scan_.active) {
    if (context && gdk_drag_context_get_protocol(context->gobj()) !=
                       GDK_DRAG_PROTO_NONE) {
      context->drag_finish(false, false, time);
    }
    return;
  }
  if (context && gdk_drag_context_get_protocol(context->gobj()) !=
                     GDK_DRAG_PROTO_NONE) {
    context->drag_finish(true, false, time);
  }
  std::vector<Glib::ustring> uris = data.get_uris();
  if (uris.empty()) {
    uris = parse_uri_list_fallback(
        reinterpret_cast<const char*>(data.get_data()), data.get_length());
  }
  open_dropped_uris(uris);
}

void MainWindow::on_paste() {
  if (loading_ || find_scan_.active) {
    return;
  }
  g_signal_emit_by_name(text_view_.gobj(), "paste-clipboard");
  update_undo_redo_sensitivity();
}

void MainWindow::on_select_all() {
  if (loading_) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  buf->select_range(buf->begin(), buf->end());
}

void MainWindow::remember_recent(const std::string& path) {
  app_.remember_recent(path);
}

void MainWindow::rebuild_recents_menu() {
  if (!recents_menu_) {
    return;
  }
  for (auto* child : recents_menu_->get_children()) {
    recents_menu_->remove(*child);
  }
  const auto& recents = app_.recents();
  if (recents.empty()) {
    auto* empty = Gtk::manage(new Gtk::MenuItem("(No recent files)"));
    empty->set_sensitive(false);
    recents_menu_->append(*empty);
  } else {
    for (const auto& path : recents) {
      auto* item = Gtk::manage(new Gtk::MenuItem(path));
      item->signal_activate().connect(
          [this, path]() { on_open_recent(path); });
      recents_menu_->append(*item);
    }
  }
  recents_menu_->show_all();
}

void MainWindow::set_encoding(const std::string& encoding) {
  if (encoding_ == encoding) {
    update_status();
    return;
  }
  encoding_ = encoding;
  if (encoding_ == saved_encoding_) {
    // Back on the encoding that was loaded or last saved: the BOM state
    // goes back to what that encoding had on disk.
    bom_ = saved_bom_;
  } else if (is_utf16(encoding_)) {
    // New UTF-16 files get a BOM, as Windows Notepad writes them.
    bom_ = true;
  } else {
    // A different UTF-8 or ISO-8859-1 encoding starts without a BOM.
    bom_ = false;
  }
  if (!seeding_) {
    encoding_dirty_ = (encoding_ != saved_encoding_);
    refresh_dirty_from_buffer();
    if (latin1_fallback_ && encoding_ != "ISO-8859-1") {
      show_info(InfoKind::SaveHint,
                "Save with Encoding only changes how this text is written. "
                "It was read as Latin-1, so it will be saved exactly as it "
                "looks now. To read the file as " + encoding_label(encoding_) +
                    " instead, use Text \u2192 Reopen with Encoding.");
    }
  }
  update_status();
}

void MainWindow::on_save_encoding_item(Gtk::RadioMenuItem* item,
                                       const std::string& encoding) {
  if (loading_) {
    return;
  }
  if (item && item->get_active() && !seeding_) {
    set_encoding(encoding);
  }
}

bool MainWindow::reopen_with_encoding(const std::string& encoding) {
  if (file_path_.empty() || loading_ || find_scan_.active) {
    return false;
  }
  const auto alive = alive_;
  if (dirty_) {
    bool discard = false;
    if (const char* hook = test_discard()) {
      discard = std::strcmp(hook, "cancel") != 0;
    } else if (!test_mode()) {
      Gtk::MessageDialog dlg(*this, "Discard changes and reopen?", false,
                             Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
      dlg.set_secondary_text(
          "Reopening reads \"" + current_basename() + "\" from disk as " +
          encoding_label(encoding) +
          ". The changes in this window will be lost.");
      dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
      dlg.add_button("_Discard and Reopen", Gtk::RESPONSE_ACCEPT);
      dlg.set_default_response(Gtk::RESPONSE_CANCEL);
      discard = run_window_modal(dlg) == Gtk::RESPONSE_ACCEPT;
      if (!*alive) {
        return false;
      }
    }
    if (!discard) {
      return false;
    }
  }
  const std::string path = file_path_;
  reopen_forced_ = encoding;
  const bool ok = open_file_body(path);
  if (!*alive) {
    return ok;
  }
  reopen_forced_.clear();
  return ok;
}

void MainWindow::show_info(InfoKind kind, const Glib::ustring& text) {
  info_kind_ = kind;
  info_label_.set_text(text);
  if (auto* area = dynamic_cast<Gtk::Container*>(info_bar_.get_action_area())) {
    for (auto* child : area->get_children()) {
      area->remove(*child);
      delete child;
    }
  }
  info_bar_.set_message_type(kind == InfoKind::LongLines || kind == InfoKind::SaveHint
                                 ? Gtk::MESSAGE_INFO
                                 : Gtk::MESSAGE_WARNING);
  if (kind == InfoKind::InvalidUtf8) {
    info_bar_.add_button("Reopen as _UTF-8", 1);
    info_bar_.add_button("_Keep Latin-1", Gtk::RESPONSE_CLOSE);
  } else if (kind == InfoKind::SaveHint) {
    if (encoding_ == "UTF-16LE") {
      info_bar_.add_button("Reopen as UTF-16 _LE", 3);
    } else if (encoding_ == "UTF-16BE") {
      info_bar_.add_button("Reopen as UTF-16 _BE", 4);
    } else {
      info_bar_.add_button("Reopen as _UTF-8", 1);
    }
  }
  if (kind == InfoKind::Replaced) {
    info_bar_.add_button("Reopen as _Latin-1", 2);
  }
  info_bar_.show();
}

void MainWindow::hide_info() {
  info_kind_ = InfoKind::Hidden;
  info_bar_.hide();
}

void MainWindow::on_info_response(int response) {
  hide_info();
  if (response == 1) {
    reopen_with_encoding("UTF-8");
  } else if (response == 2) {
    reopen_with_encoding("ISO-8859-1");
  } else if (response == 3) {
    reopen_with_encoding("UTF-16LE");
  } else if (response == 4) {
    reopen_with_encoding("UTF-16BE");
  }
}

void MainWindow::reset_document_extras() {
  bom_ = false;
  saved_bom_ = false;
  latin1_fallback_ = false;
  invalid_utf8_offset_ = -1;
  virtual_breaks_ = 0;
  hide_info();
}

void MainWindow::set_open_preference(bool utf8) {
  prefer_utf8_ = utf8;
  open_charset_ = utf8 ? "UTF-8" : "ISO-8859-1";
  app_.set_open_charset(open_charset_, prefer_utf8_);
}

void MainWindow::sync_encoding_radios() {
  const bool was = seeding_;
  seeding_ = true;
  if (reopen_enc_item_) {
    reopen_enc_item_->set_sensitive(!file_path_.empty());
  }
  if (encoding_ == "ISO-8859-1") {
    if (enc_latin1_item_) {
      enc_latin1_item_->set_active(true);
    }
  } else if (encoding_ == "UTF-16LE" && enc_utf16le_item_) {
    enc_utf16le_item_->set_active(true);
  } else if (encoding_ == "UTF-16BE" && enc_utf16be_item_) {
    enc_utf16be_item_->set_active(true);
  } else if (enc_utf8_item_) {
    enc_utf8_item_->set_active(true);
  }
  seeding_ = was;
}

void MainWindow::on_encoding_utf8() {
  if (loading_) {
    return;
  }
  if (enc_utf8_item_ && enc_utf8_item_->get_active()) {
    if (seeding_) {
      return;
    }
    set_encoding("UTF-8");
  }
}

void MainWindow::on_encoding_latin1() {
  if (loading_) {
    return;
  }
  if (enc_latin1_item_ && enc_latin1_item_->get_active()) {
    if (seeding_) {
      return;
    }
    set_encoding("ISO-8859-1");
  }
}

void MainWindow::on_open_pref_utf8() {
  if (open_utf8_item_ && open_utf8_item_->get_active() && !seeding_) {
    set_open_preference(true);
  }
}

void MainWindow::on_open_pref_latin1() {
  if (open_latin1_item_ && open_latin1_item_->get_active() && !seeding_) {
    set_open_preference(false);
  }
}

void MainWindow::remember_source_lines(const Glib::ustring& text,
                                       const std::vector<char>& kinds) {
  source_lines_.clear();
  // Saving only needs the per-line break. Copying every line of a large
  // file here is a multi-second stall on the main thread, and
  // apply_line_endings reads the kind, not the text.
  if (!kinds.empty()) {
    source_lines_.reserve(kinds.size() + 1);
    for (char kind : kinds) {
      SourceLine line;
      line.kind = kind;
      source_lines_.push_back(std::move(line));
    }
  } else {
    const auto parts = split_lf_lines(std::string(text.data(), text.bytes()));
    source_lines_.reserve(parts.size() + 1);
    for (const auto& part : parts) {
      SourceLine line;
      line.text = part.text;
      line.kind = part.nl ? style_kind(newline_style_) : 0;
      source_lines_.push_back(std::move(line));
    }
  }
  // GtkTextBuffer counts a trailing newline as an extra empty line. Keep a
  // kind-0 entry for it so later inserts land on the same index.
  if (!source_lines_.empty() && source_lines_.back().kind != 0) {
    SourceLine phantom;
    phantom.kind = 0;
    source_lines_.push_back(std::move(phantom));
  }
}

void MainWindow::clear_ending_history() {
  ending_undo_.clear();
  ending_redo_.clear();
  pending_kinds_.clear();
  have_pending_kinds_ = false;
  ending_snapshotted_ = false;
  ending_action_snapshot_ = false;
  ending_pre_snapshot_ = false;
  ending_outside_snapshot_ = false;
  ending_last_group_known_ = next_undo_group(buffer(), ending_last_group_);
}

std::vector<char> MainWindow::ending_kinds() const {
  std::vector<char> kinds;
  kinds.reserve(source_lines_.size());
  for (const auto& line : source_lines_) {
    kinds.push_back(line.kind);
  }
  return kinds;
}

void MainWindow::apply_ending_kinds(const std::vector<char>& kinds) {
  source_lines_.resize(kinds.size());
  for (std::size_t i = 0; i < kinds.size(); ++i) {
    source_lines_[i].kind = kinds[i];
  }
  // Undo/redo can restore 'v' display breaks that an erase removed and
  // counted down, so the count must follow the restored kinds.
  virtual_breaks_ = count_virtual_breaks_in_source_lines();
}

void MainWindow::snapshot_endings() {
  if (ending_restore_ || seeding_ || source_lines_.empty()) {
    return;
  }
  if (in_user_action_ && ending_snapshotted_) {
    return;
  }
  ending_undo_.push_back(ending_kinds());
  // GtkSourceBuffer keeps at most 100 undo steps; so does this stack. A
  // snapshot pushed inside a user action is only provisional until the
  // action ends (it may merge into the previous undo step), so the trim
  // waits for settle_ending_snapshot().
  if (!in_user_action_ && ending_undo_.size() > 101) {
    ending_undo_.erase(ending_undo_.begin());
  }
  ending_redo_.clear();
  if (in_user_action_) {
    ending_snapshotted_ = true;
    ending_action_snapshot_ = true;
  } else {
    // Either an edit outside any user action (already merged or appended
    // by the undo manager) or a snapshot taken just before an action.
    ending_outside_snapshot_ = true;
  }
}

void MainWindow::settle_ending_snapshot() {
  if (history_replay_ || ending_restore_ || seeding_) {
    ending_action_snapshot_ = false;
    ending_last_group_known_ = next_undo_group(buffer(), ending_last_group_);
    return;
  }
  if (!ending_action_snapshot_) {
    ending_last_group_known_ = next_undo_group(buffer(), ending_last_group_);
    return;
  }
  ending_action_snapshot_ = false;
  void* now = nullptr;
  if (ending_group_known_ && next_undo_group(buffer(), now) &&
      now == ending_group_at_begin_ && !ending_undo_.empty()) {
    // The action was merged into the previous undo step (coalesced
    // typing, Backspace, or Delete), so undo will revert both together.
    // Drop the snapshot that was pushed for this action alone.
    ending_undo_.pop_back();
  }
  if (ending_undo_.size() > 100) {
    ending_undo_.erase(ending_undo_.begin());
  }
  ending_last_group_known_ = next_undo_group(buffer(), ending_last_group_);
}

void MainWindow::settle_outside_ending_snapshot() {
  if (!ending_outside_snapshot_) {
    return;
  }
  ending_outside_snapshot_ = false;
  if (in_user_action_ || history_replay_ || ending_restore_ || seeding_) {
    return;
  }
  void* now = nullptr;
  if (ending_last_group_known_ && next_undo_group(buffer(), now) &&
      now == ending_last_group_ && !ending_undo_.empty()) {
    // Merged into the previous undo step.
    ending_undo_.pop_back();
  }
  if (ending_undo_.size() > 100) {
    ending_undo_.erase(ending_undo_.begin());
  }
  ending_last_group_known_ = next_undo_group(buffer(), ending_last_group_);
}

void MainWindow::track_inserted_endings(const Gtk::TextIter& pos,
                                       const Glib::ustring& text) {
  if (seeding_ || ending_restore_ || source_lines_.empty()) {
    return;
  }
  auto buf = buffer();
  if (!buf ||
      static_cast<int>(source_lines_.size()) != buf->get_line_count()) {
    source_lines_.clear();
    clear_ending_history();
    return;
  }
  snapshot_endings();
  const int newlines =
      static_cast<int>(count_newlines(text.data(), text.bytes()));
  if (newlines <= 0) {
    return;
  }
  const int line = pos.get_line();
  if (line < 0 || line > static_cast<int>(source_lines_.size())) {
    source_lines_.clear();
    clear_ending_history();
    return;
  }
  // The inserted breaks are new, so they take the document's dominant
  // style. The line that was split keeps the ending that was already there,
  // which shifts right with the text after the insertion point.
  SourceLine added;
  added.kind = style_kind(newline_style_);
  source_lines_.insert(source_lines_.begin() + line,
                       static_cast<std::size_t>(newlines), added);
}

void MainWindow::track_erased_endings(const Gtk::TextIter& start,
                                     const Gtk::TextIter& end) {
  if (seeding_ || ending_restore_ || source_lines_.empty()) {
    return;
  }
  auto buf = buffer();
  if (!buf ||
      static_cast<int>(source_lines_.size()) != buf->get_line_count()) {
    source_lines_.clear();
    clear_ending_history();
    return;
  }
  snapshot_endings();
  const int start_line = start.get_line();
  const int end_line = end.get_line();
  if (start_line == end_line) {
    return;
  }
  if (start_line < 0 || end_line < start_line ||
      end_line > static_cast<int>(source_lines_.size())) {
    source_lines_.clear();
    clear_ending_history();
    return;
  }
  // Each deleted newline drops that line's ending. The line the deletion
  // ends on keeps its own ending and receives the surviving text.
  if (virtual_breaks_ > 0) {
    for (int i = start_line; i < end_line; ++i) {
      if (source_lines_[static_cast<std::size_t>(i)].kind == 'v' &&
          virtual_breaks_ > 0) {
        --virtual_breaks_;
      }
    }
  }
  source_lines_.erase(source_lines_.begin() + start_line,
                      source_lines_.begin() + end_line);
}

void MainWindow::remember_file_identity(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    have_file_id_ = false;
    return;
  }
  have_file_id_ = true;
  file_dev_ = static_cast<std::uint64_t>(st.st_dev);
  file_ino_ = static_cast<std::uint64_t>(st.st_ino);
  file_mtime_sec_ = static_cast<std::int64_t>(st.st_mtim.tv_sec);
  file_mtime_nsec_ = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
}

MainWindow::DiskChangeChoice MainWindow::confirm_file_changed(
    const std::string& /*path*/) {
  if (const char* choice = test_replace()) {
    if (std::strcmp(choice, "reload") == 0) {
      return DiskChangeChoice::Reload;
    }
    if (std::strcmp(choice, "allow") == 0) {
      return DiskChangeChoice::Replace;
    }
    return DiskChangeChoice::Cancel;
  }
  if (test_mode()) {
    return DiskChangeChoice::Replace;
  }
  Gtk::MessageDialog dlg(*this, "This file changed on disk.", false,
                         Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
  dlg.set_secondary_text(
      "\"" + current_basename() +
      "\" was modified after it was opened. Replace it with the text in "
      "this window, or reload the copy on disk?");
  dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dlg.add_button("_Reload", Gtk::RESPONSE_APPLY);
  // Distinct mnemonic from _Reload so Alt+R activates Reload.
  dlg.add_button("Re_place", Gtk::RESPONSE_ACCEPT);
  dlg.set_default_response(Gtk::RESPONSE_CANCEL);
  const int resp = run_window_modal(dlg);
  if (resp == Gtk::RESPONSE_ACCEPT) {
    return DiskChangeChoice::Replace;
  }
  if (resp == Gtk::RESPONSE_APPLY) {
    return DiskChangeChoice::Reload;
  }
  return DiskChangeChoice::Cancel;
}

bool MainWindow::buffer_has_long_line() {
  if (long_line_present_) {
    return true;
  }
  auto buf = buffer();
  if (!buf) {
    return false;
  }
  const int lines = buf->get_line_count();
  for (int i = 0; i < lines; ++i) {
    if (buf->get_iter_at_line(i).get_chars_in_line() >= kLongLineChars) {
      long_line_present_ = true;
      return true;
    }
  }
  return false;
}

void MainWindow::note_line_length(int chars_in_line) {
  if (chars_in_line >= kLongLineChars) {
    long_line_present_ = true;
  }
}

void MainWindow::sync_long_line_window() {
  if (syncing_long_line_ || !long_hidden_tag_) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }

  auto preserve_modified = [&](const bool modified) {
    if (buf->get_modified() != modified) {
      buf->set_modified(modified);
    }
  };
  auto clear_hide = [&]() {
    syncing_long_line_ = true;
    const bool modified = buf->get_modified();
    buf->remove_tag(long_hidden_tag_, buf->begin(), buf->end());
    preserve_modified(modified);
    syncing_long_line_ = false;
    long_window_line_ = -1;
    long_window_begin_ = 0;
    long_window_end_ = 0;
    long_window_dirty_ = false;
  };

  if (text_view_.get_wrap_mode() != Gtk::WRAP_NONE) {
    long_line_present_ = false;
    if (long_window_line_ >= 0 || long_window_dirty_) {
      clear_hide();
    }
    return;
  }

  auto iter = buf->get_iter_at_mark(buf->get_insert());
  const int line = iter.get_line();
  Gtk::TextIter line_start = buf->get_iter_at_line(line);
  int chars = line_start.get_chars_in_line();
  const bool has_break = line + 1 < buf->get_line_count();
  int content = chars;
  if (has_break && content > 0) {
    --content;
  }
  if (content >= kLongLineChars) {
    long_line_present_ = true;
  }

  if (content <= kLongLineWindow) {
    if (long_window_line_ == line || long_window_dirty_) {
      clear_hide();
      if (content < kLongLineChars) {
        long_line_present_ = false;
      }
    }
    return;
  }

  long_line_present_ = true;
  int line_off = iter.get_line_offset();
  if (line_off > content) {
    line_off = content;
  }
  int vis_begin = line_off - kLongLineWindow / 2;
  if (vis_begin < 0) {
    vis_begin = 0;
  }
  int vis_end = vis_begin + kLongLineWindow;
  if (vis_end > content) {
    vis_end = content;
    vis_begin = std::max(0, vis_end - kLongLineWindow);
  }

  const int line_start_off = line_start.get_offset();
  syncing_long_line_ = true;
  const bool modified = buf->get_modified();
  if (!long_window_dirty_ && long_window_line_ == line &&
      long_window_end_ > long_window_begin_) {
    if (vis_begin > long_window_begin_) {
      buf->apply_tag(long_hidden_tag_,
                     buf->get_iter_at_offset(line_start_off + long_window_begin_),
                     buf->get_iter_at_offset(line_start_off + vis_begin));
    } else if (vis_begin < long_window_begin_) {
      buf->remove_tag(long_hidden_tag_,
                      buf->get_iter_at_offset(line_start_off + vis_begin),
                      buf->get_iter_at_offset(line_start_off + long_window_begin_));
    }
    if (vis_end < long_window_end_) {
      buf->apply_tag(long_hidden_tag_,
                     buf->get_iter_at_offset(line_start_off + vis_end),
                     buf->get_iter_at_offset(line_start_off + long_window_end_));
    } else if (vis_end > long_window_end_) {
      buf->remove_tag(long_hidden_tag_,
                      buf->get_iter_at_offset(line_start_off + long_window_end_),
                      buf->get_iter_at_offset(line_start_off + vis_end));
    }
  } else {
    buf->remove_tag(long_hidden_tag_, buf->begin(), buf->end());
    if (vis_begin > 0) {
      buf->apply_tag(long_hidden_tag_, line_start,
                     buf->get_iter_at_offset(line_start_off + vis_begin));
    }
    if (vis_end < content) {
      buf->apply_tag(long_hidden_tag_,
                     buf->get_iter_at_offset(line_start_off + vis_end),
                     buf->get_iter_at_offset(line_start_off + content));
    }
  }
  long_window_line_ = line;
  long_window_begin_ = vis_begin;
  long_window_end_ = vis_end;
  long_window_dirty_ = false;
  preserve_modified(modified);
  syncing_long_line_ = false;
}

void MainWindow::maybe_restore_wrap() {
  if (seeding_ || !app_.wrap_text()) {
    return;
  }
  if (text_view_.get_wrap_mode() != Gtk::WRAP_NONE) {
    return;
  }
  if (buffer_has_long_line()) {
    return;
  }
  suppress_wrap_pref_ = true;
  text_view_.set_wrap_mode(Gtk::WRAP_WORD_CHAR);
  if (wrap_item_ && !wrap_item_->get_active()) {
    wrap_item_->set_active(true);
  }
  suppress_wrap_pref_ = false;
}

Gtk::TextSearchFlags MainWindow::search_flags(const FindOptions& opts) const {
  Gtk::TextSearchFlags flags = Gtk::TEXT_SEARCH_TEXT_ONLY;
  if (!opts.case_sensitive) {
    flags |= Gtk::TEXT_SEARCH_CASE_INSENSITIVE;
  }
  return flags;
}

bool MainWindow::has_virtual_breaks(
    const Glib::RefPtr<Gsv::Buffer>& buf) const {
  return buf && virtual_breaks_ > 0 &&
         static_cast<int>(source_lines_.size()) == buf->get_line_count();
}

std::size_t MainWindow::count_virtual_breaks_in_source_lines() const {
  std::size_t n = 0;
  for (const auto& line : source_lines_) {
    if (line.kind == 'v') {
      ++n;
    }
  }
  return n;
}

bool MainWindow::search_with_virtual_breaks(
    const Glib::RefPtr<Gsv::Buffer>& buf, const Gtk::TextIter& from,
    const Gtk::TextIter& limit, const Glib::ustring& needle,
    bool case_sensitive, bool backward, Gtk::TextIter& match_start,
    Gtk::TextIter& match_end) const {
  if (!buf || needle.empty()) {
    return false;
  }
  Gtk::TextIter range_a = backward ? limit : from;
  Gtk::TextIter range_b = backward ? from : limit;
  if (range_a.compare(range_b) >= 0) {
    return false;
  }
  const int base_off = range_a.get_offset();
  const Glib::ustring raw = buf->get_text(range_a, range_b, true);
  const std::string& bytes = raw.raw();

  // Strip synthetic 'v' virtual line breaks while recording the logical
  // character offset of each skipped break so any match maps back to exact
  // buffer offsets in O(log V).
  std::string logical;
  logical.reserve(bytes.size());
  std::vector<int> vbreaks;
  int line = range_a.get_line();
  int lchars = 0;
  std::size_t pos = 0;
  while (pos < bytes.size()) {
    const std::size_t nl = bytes.find('\n', pos);
    const std::size_t seg_end = (nl == std::string::npos) ? bytes.size() : nl;
    if (seg_end > pos) {
      const char* seg = bytes.data() + pos;
      const std::size_t seg_len = seg_end - pos;
      logical.append(seg, seg_len);
      lchars += static_cast<int>(
          g_utf8_strlen(seg, static_cast<gssize>(seg_len)));
    }
    if (nl == std::string::npos) {
      break;
    }
    const bool is_virtual =
        line >= 0 && static_cast<std::size_t>(line) < source_lines_.size() &&
        source_lines_[static_cast<std::size_t>(line)].kind == 'v';
    if (is_virtual) {
      vbreaks.push_back(lchars);
    } else {
      logical.push_back('\n');
      ++lchars;
    }
    ++line;
    pos = nl + 1;
  }

  auto map_to_iters = [&](int lstart, int lend) {
    const int vb_before_start = static_cast<int>(
        std::upper_bound(vbreaks.begin(), vbreaks.end(), lstart) -
        vbreaks.begin());
    const int vb_before_end = static_cast<int>(
        std::lower_bound(vbreaks.begin(), vbreaks.end(), lend) -
        vbreaks.begin());
    match_start = buf->get_iter_at_offset(base_off + lstart + vb_before_start);
    match_end = buf->get_iter_at_offset(base_off + lend + vb_before_end);
  };

  if (case_sensitive) {
    const std::string& nbytes = needle.raw();
    if (nbytes.size() > logical.size()) {
      return false;
    }
    const std::size_t found =
        backward ? logical.rfind(nbytes) : logical.find(nbytes);
    if (found == std::string::npos) {
      return false;
    }
    const int lstart = static_cast<int>(
        g_utf8_strlen(logical.data(), static_cast<gssize>(found)));
    const int lend = lstart + static_cast<int>(needle.length());
    map_to_iters(lstart, lend);
    return true;
  }

  // Case-insensitive search: ASCII fast path, Unicode casefold fallback.
  auto is_ascii_str = [](const char* data, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
      if (static_cast<unsigned char>(data[i]) >= 128) {
        return false;
      }
    }
    return true;
  };
  const std::string& nbytes = needle.raw();
  if (is_ascii_str(nbytes.data(), nbytes.size()) &&
      is_ascii_str(logical.data(), logical.size())) {
    if (nbytes.size() > logical.size()) {
      return false;
    }
    std::string fl(logical.size(), '\0');
    for (std::size_t i = 0; i < logical.size(); ++i) {
      fl[i] = static_cast<char>(g_ascii_tolower(logical[i]));
    }
    std::string fn(nbytes.size(), '\0');
    for (std::size_t i = 0; i < nbytes.size(); ++i) {
      fn[i] = static_cast<char>(g_ascii_tolower(nbytes[i]));
    }
    const std::size_t found = backward ? fl.rfind(fn) : fl.find(fn);
    if (found == std::string::npos) {
      return false;
    }
    map_to_iters(static_cast<int>(found),
                 static_cast<int>(found + fn.size()));
    return true;
  }

  // General Unicode casefold with per-character byte boundary map.
  const Glib::ustring folded_needle = needle.casefold();
  const std::string& fn = folded_needle.raw();
  if (fn.empty()) {
    return false;
  }
  std::string fl;
  fl.reserve(logical.size());
  std::vector<std::size_t> char_byte_starts;
  char_byte_starts.reserve(static_cast<std::size_t>(lchars) + 1);
  const char* p = logical.data();
  const char* const p_end = logical.data() + logical.size();
  while (p < p_end) {
    char_byte_starts.push_back(fl.size());
    const char* next = g_utf8_next_char(p);
    gchar* cf = g_utf8_casefold(p, static_cast<gssize>(next - p));
    if (cf) {
      fl.append(cf);
      g_free(cf);
    }
    p = next;
  }
  char_byte_starts.push_back(fl.size());
  if (fn.size() > fl.size()) {
    return false;
  }
  std::size_t search_pos = backward ? fl.size() : 0;
  while (true) {
    const std::size_t found =
        backward ? fl.rfind(fn, search_pos) : fl.find(fn, search_pos);
    if (found == std::string::npos) {
      return false;
    }
    const std::size_t found_end = found + fn.size();
    const auto it_s = std::lower_bound(char_byte_starts.begin(),
                                       char_byte_starts.end(), found);
    const auto it_e = std::lower_bound(char_byte_starts.begin(),
                                       char_byte_starts.end(), found_end);
    if (it_s != char_byte_starts.end() && *it_s == found &&
        it_e != char_byte_starts.end() && *it_e == found_end) {
      const int lstart = static_cast<int>(it_s - char_byte_starts.begin());
      const int lend = static_cast<int>(it_e - char_byte_starts.begin());
      map_to_iters(lstart, lend);
      return true;
    }
    if (backward) {
      if (found == 0) {
        return false;
      }
      search_pos = found - 1;
    } else {
      search_pos = found + 1;
      if (search_pos >= fl.size()) {
        return false;
      }
    }
  }
}

std::vector<char> MainWindow::compute_replaced_kinds(
    const Glib::RefPtr<Gsv::Buffer>& buf,
    const std::vector<std::pair<int, int>>& hits,
    const Glib::ustring& repl) const {
  if (!buf || source_lines_.empty() ||
      static_cast<int>(source_lines_.size()) != buf->get_line_count()) {
    return {};
  }
  std::vector<char> kinds = ending_kinds();
  const int repl_nl =
      static_cast<int>(count_newlines(repl.data(), repl.bytes()));
  const char new_kind = style_kind(newline_style_);
  for (auto it = hits.rbegin(); it != hits.rend(); ++it) {
    const int line_a = buf->get_iter_at_offset(it->first).get_line();
    const int line_b = buf->get_iter_at_offset(it->second).get_line();
    if (line_a < 0 || line_b < line_a ||
        line_b > static_cast<int>(kinds.size())) {
      return {};
    }
    if (line_b > line_a) {
      kinds.erase(kinds.begin() + line_a, kinds.begin() + line_b);
    }
    if (repl_nl > 0) {
      kinds.insert(kinds.begin() + line_a, static_cast<std::size_t>(repl_nl),
                   new_kind);
    }
  }
  return kinds;
}

bool MainWindow::is_entire_word(const Gtk::TextIter& start,
                                const Gtk::TextIter& end) const {
  auto is_word_char = [](gunichar c) {
    return c != 0 && (g_unichar_isalnum(c) || c == '_' || c == '-');
  };
  const bool vbreaks = has_virtual_breaks(doc_buffer_);
  bool left_ok = true;
  if (!start.is_start()) {
    auto prev = start;
    while (prev.backward_char()) {
      if (vbreaks && prev.get_char() == '\n') {
        const int ln = prev.get_line();
        if (ln >= 0 && static_cast<std::size_t>(ln) < source_lines_.size() &&
            source_lines_[static_cast<std::size_t>(ln)].kind == 'v') {
          continue;
        }
      }
      left_ok = !is_word_char(prev.get_char());
      break;
    }
  }
  bool right_ok = true;
  if (!end.is_end()) {
    auto next = end;
    while (!next.is_end()) {
      if (vbreaks && next.get_char() == '\n') {
        const int ln = next.get_line();
        if (ln >= 0 && static_cast<std::size_t>(ln) < source_lines_.size() &&
            source_lines_[static_cast<std::size_t>(ln)].kind == 'v') {
          if (!next.forward_char()) {
            break;
          }
          continue;
        }
      }
      right_ok = !is_word_char(next.get_char());
      break;
    }
  }
  return left_ok && right_ok;
}

void MainWindow::ensure_find_marks() {
  auto buf = buffer();
  if (!sel_only_start_mark_) {
    sel_only_start_mark_ =
        buf->create_mark("lunduke-sel-only-start", buf->begin(), true);
    sel_only_end_mark_ =
        buf->create_mark("lunduke-sel-only-end", buf->begin(), false);
  }
  if (!extend_anchor_mark_) {
    extend_anchor_mark_ =
        buf->create_mark("lunduke-extend-anchor", buf->begin(), true);
  }
  if (!last_match_start_) {
    last_match_start_ =
        buf->create_mark("lunduke-last-match-start", buf->begin(), true);
    last_match_end_ =
        buf->create_mark("lunduke-last-match-end", buf->begin(), false);
  }
}

void MainWindow::pin_selection_only_range() {
  auto buf = buffer();
  Gtk::TextIter a, b;
  if (!buf->get_selection_bounds(a, b) || a == b) {
    return;
  }
  ensure_find_marks();
  buf->move_mark(sel_only_start_mark_, a);
  buf->move_mark(sel_only_end_mark_, b);
  sel_only_range_valid_ = true;
}

void MainWindow::clear_selection_only_range() {
  sel_only_range_valid_ = false;
}

void MainWindow::clear_extend_anchor() {
  extend_anchor_valid_ = false;
}

bool MainWindow::selection_matches_needle(const FindOptions& opts,
                                          const Gtk::TextIter& a,
                                          const Gtk::TextIter& b) const {
  auto buf = doc_buffer_;
  Glib::ustring selected =
      buf ? Glib::ustring(extract_logical_range(buf, a, b)) : a.get_text(b);
  Glib::ustring needle = opts.search_for;
  if (!opts.case_sensitive) {
    selected = selected.casefold();
    needle = needle.casefold();
  }
  return selected == needle;
}

bool MainWindow::get_search_bounds(const FindOptions& opts, Gtk::TextIter& begin,
                                   Gtk::TextIter& end) {
  auto buf = buffer();
  if (opts.search_selection_only) {
    // Prefer the range pinned when Find opened / Selection Only engaged so a
    // successful match (which reselection) does not shrink the search scope.
    if (sel_only_range_valid_ && sel_only_start_mark_ && sel_only_end_mark_) {
      begin = buf->get_iter_at_mark(sel_only_start_mark_);
      end = buf->get_iter_at_mark(sel_only_end_mark_);
      if (begin < end) {
        return true;
      }
    }
    Gtk::TextIter sel_a, sel_b;
    if (buf->get_selection_bounds(sel_a, sel_b) && sel_a != sel_b) {
      begin = sel_a;
      end = sel_b;
      ensure_find_marks();
      buf->move_mark(sel_only_start_mark_, sel_a);
      buf->move_mark(sel_only_end_mark_, sel_b);
      sel_only_range_valid_ = true;
      return true;
    }
    // No selection: do not fall through to the whole buffer.
    begin = buf->begin();
    end = begin;
    return false;
  }
  begin = buf->begin();
  end = buf->end();
  return true;
}

MainWindow::FindMatchResult MainWindow::find_match(const FindOptions& opts, bool from_next) {
  struct Reentry {
    Application& app;
    explicit Reentry(Application& a) : app(a) { app.push_reentry(); }
    ~Reentry() { app.pop_reentry(); }
  } reentry(app_);
  if (opts.search_for.empty()) {
    return FindMatchResult::NotFound;
  }
  auto buf = buffer();
  const auto flags = search_flags(opts);

  if (!opts.search_selection_only) {
    clear_selection_only_range();
  }
  if (!opts.extend_selection) {
    clear_extend_anchor();
  }

  Gtk::TextIter range_begin, range_end;
  if (!get_search_bounds(opts, range_begin, range_end)) {
    return FindMatchResult::NotFound;
  }

  Gtk::TextIter start;
  Gtk::TextIter sel_a, sel_b;
  const bool have_sel =
      buf->get_selection_bounds(sel_a, sel_b) && sel_a != sel_b;
  // Extend continues past an existing selection/anchor so the span can grow.
  // With no selection yet, Start at Top still applies (FR-B01 / first hit).
  // When Extend is off, Start at Top is unchanged (FR-D03).
  const bool extending_existing =
      opts.extend_selection && (have_sel || extend_anchor_valid_);
  const bool honor_start_at_top =
      opts.start_at_top && !from_next && !extending_existing;

  if (honor_start_at_top) {
    // Searching backward from the start of the range finds nothing.
    // "Start at top" in that direction begins at the end of the range.
    start = opts.search_backwards ? range_end : range_begin;
  } else {
    start = buf->get_iter_at_mark(buf->get_insert());

    if (opts.extend_selection && have_sel) {
      // Grow forward from selection end (or backward from selection start).
      start = opts.search_backwards ? sel_a : sel_b;
      if (!extend_anchor_valid_) {
        ensure_find_marks();
        buf->move_mark(extend_anchor_mark_,
                       opts.search_backwards ? sel_b : sel_a);
        extend_anchor_valid_ = true;
      }
    } else {
      if (opts.search_selection_only) {
        if (start < range_begin || start > range_end) {
          start = opts.search_backwards ? range_end : range_begin;
        }
      }
      if (from_next || (!opts.start_at_top) || opts.extend_selection) {
        // Move past the current selection only when it is exactly the needle.
        // Stepping an extra character when it is not makes forward_search
        // miss a match that starts at the cursor (the second "x" in "xx",
        // and Wrap Around then jumps to an earlier hit).
        if (have_sel && selection_matches_needle(opts, sel_a, sel_b)) {
          start = opts.search_backwards ? sel_a : sel_b;
        }
      }
    }

    if (opts.search_selection_only) {
      if (start < range_begin) {
        start = range_begin;
      }
      if (start > range_end) {
        start = range_end;
      }
    }
  }

  const auto alive = alive_;
  const std::uint64_t start_gen = buffer_generation_;
  const std::uint64_t my_seq = ++find_match_seq_;
  const bool was_visible = get_visible();
  bool aborted = false;
  auto still_valid = [&]() -> bool {
    if (!*alive) {
      return false;
    }
    if (was_visible && !get_visible()) {
      return false;
    }
    if (buffer() != buf) {
      return false;
    }
    if (buffer_generation_ != start_gen || find_match_seq_ != my_seq) {
      return false;
    }
    return true;
  };

  auto try_search = [&](const Gtk::TextIter& from, bool wrap_pass) -> bool {
    Gtk::TextIter match_start, match_end;
    Gtk::TextIter cursor = from;
    const int guard = buf->get_char_count() + 2;
    const bool vbreaks = has_virtual_breaks(buf);
    const int base_extend =
        std::max(0, static_cast<int>(opts.search_for.length()) - 1);
    const int extend =
        vbreaks ? base_extend + (base_extend / static_cast<int>(kVirtualChunk)) + 4
                : base_extend;
    auto yield_slice = []() {
      // One turn so a timer can run, then a few already-queued events.
      g_main_context_iteration(nullptr, FALSE);
      int spins = 0;
      while (g_main_context_pending(nullptr) && spins < 8) {
        g_main_context_iteration(nullptr, FALSE);
        ++spins;
      }
    };
    for (int i = 0; i < guard; ++i) {
      bool found = false;
      bool limited = false;
      Gtk::TextIter slice_bound = cursor;
      Gtk::TextIter search_limit;
      if (opts.search_backwards) {
        if (slice_bound.backward_chars(kFindSliceChars) &&
            slice_bound > range_begin) {
          limited = true;
        } else if (slice_bound < range_begin) {
          slice_bound = range_begin;
        }
        if (slice_bound < range_begin) {
          slice_bound = range_begin;
        }
        if (!limited) {
          slice_bound = range_begin;
        }
        search_limit = slice_bound;
        if (limited && extend > 0) {
          Gtk::TextIter ext = slice_bound;
          ext.backward_chars(extend);
          if (ext < range_begin) {
            ext = range_begin;
          }
          search_limit = ext;
        }
        found = vbreaks
                    ? search_with_virtual_breaks(
                          buf, cursor, search_limit, opts.search_for,
                          opts.case_sensitive, true, match_start, match_end)
                    : cursor.backward_search(opts.search_for, flags,
                                             match_start, match_end,
                                             search_limit);
      } else {
        if (slice_bound.forward_chars(kFindSliceChars) &&
            slice_bound < range_end) {
          limited = true;
        }
        if (slice_bound > range_end) {
          slice_bound = range_end;
          limited = false;
        }
        if (!limited) {
          slice_bound = range_end;
        }
        search_limit = slice_bound;
        if (limited && extend > 0) {
          Gtk::TextIter ext = slice_bound;
          int left = extend;
          while (left > 0 && ext < range_end && ext.forward_char()) {
            --left;
          }
          search_limit = ext;
        }
        found = vbreaks
                    ? search_with_virtual_breaks(
                          buf, cursor, search_limit, opts.search_for,
                          opts.case_sensitive, false, match_start, match_end)
                    : cursor.forward_search(opts.search_for, flags, match_start,
                                            match_end, search_limit);
      }
      if (!found) {
        if (!limited) {
          return false;
        }
        cursor = slice_bound;
        yield_slice();
        if (!still_valid()) {
          aborted = true;
          return false;
        }
        continue;
      }
      if (!opts.search_selection_only ||
          (match_start >= range_begin && match_end <= range_end)) {
        if (!opts.entire_word || is_entire_word(match_start, match_end)) {
          if (opts.extend_selection) {
            ensure_find_marks();
            if (!extend_anchor_valid_) {
              // Anchor at the far end opposite the search direction so growth
              // keeps the original hit while adding new matches.
              Gtk::TextIter cur_a, cur_b;
              if (buf->get_selection_bounds(cur_a, cur_b) && cur_a != cur_b) {
                buf->move_mark(extend_anchor_mark_,
                               opts.search_backwards ? cur_b : cur_a);
              } else {
                buf->move_mark(extend_anchor_mark_, match_start);
              }
              extend_anchor_valid_ = true;
            }
            Gtk::TextIter anchor = buf->get_iter_at_mark(extend_anchor_mark_);
            Gtk::TextIter ext_a =
                anchor < match_start ? anchor : match_start;
            Gtk::TextIter ext_b = anchor > match_end ? anchor : match_end;
            Gtk::TextIter cur_a, cur_b;
            if (buf->get_selection_bounds(cur_a, cur_b) && cur_a != cur_b) {
              if (cur_a < ext_a) {
                ext_a = cur_a;
              }
              if (cur_b > ext_b) {
                ext_b = cur_b;
              }
            }
            buf->select_range(ext_a, ext_b);
          } else {
            buf->select_range(match_start, match_end);
          }
          ensure_find_marks();
          buf->move_mark(last_match_start_, match_start);
          buf->move_mark(last_match_end_, match_end);
          last_match_valid_ = true;
          text_view_.scroll_to(match_start);
          update_status();
          return true;
        }
      }
      cursor = opts.search_backwards ? match_start : match_end;
      if (opts.search_backwards) {
        if (!cursor.backward_char()) {
          break;
        }
      }
      if (opts.entire_word &&
          (i + 1) % std::max(1, find_chunk_size()) == 0) {
        int spins = 0;
        while (g_main_context_pending(nullptr) && spins < 8) {
          g_main_context_iteration(nullptr, false);
          ++spins;
        }
        if (!still_valid()) {
          aborted = true;
          return false;
        }
      }
      (void)wrap_pass;
    }
    return false;
  };

  if (try_search(start, false)) {
    return FindMatchResult::Found;
  }
  // A search that stopped early is Aborted, not NotFound: the text may
  // well be there, the scan just never finished (M3, L5).
  if (aborted || !still_valid()) {
    return FindMatchResult::Aborted;
  }
  if (opts.wrap_around) {
    Gtk::TextIter wrap_from = opts.search_backwards ? range_end : range_begin;
    if (try_search(wrap_from, true)) {
      return FindMatchResult::Found;
    }
    if (aborted || !still_valid()) {
      return FindMatchResult::Aborted;
    }
  }
  return FindMatchResult::NotFound;
}

int MainWindow::count_matches(const FindOptions& opts) {
  if (opts.search_for.empty()) {
    return 0;
  }
  auto buf = buffer();
  const auto flags = search_flags(opts);
  Gtk::TextIter range_begin, range_end;
  if (!get_search_bounds(opts, range_begin, range_end)) {
    return 0;
  }

  int count = 0;
  const bool vbreaks = has_virtual_breaks(buf);
  Gtk::TextIter cursor = range_begin;
  Gtk::TextIter match_start, match_end;
  while (vbreaks ? search_with_virtual_breaks(
                       buf, cursor, range_end, opts.search_for,
                       opts.case_sensitive, false, match_start, match_end)
                 : cursor.forward_search(opts.search_for, flags, match_start,
                                         match_end, range_end)) {
    if (!opts.entire_word || is_entire_word(match_start, match_end)) {
      ++count;
    }
    cursor = match_end;
    if (match_start == match_end) {
      if (!cursor.forward_char()) {
        break;
      }
    }
  }
  return count;
}

void MainWindow::clear_find_highlights() {
  auto buf = buffer();
  if (find_tag_ && buf) {
    buf->remove_tag(find_tag_, buf->begin(), buf->end());
  }
}

void MainWindow::set_find_count(int n, bool capped) {
  if (n < 0) {
    status_find_.set_text("");
    if (status_find_frame_.get_mapped() || status_find_frame_.get_visible()) {
      status_find_frame_.hide();
    }
    return;
  }
  std::string text = std::to_string(n);
  if (capped) {
    text += "+";
  }
  text += (n == 1 && !capped) ? " match" : " matches";
  status_find_.set_text(text);
  status_find_frame_.show();
}

void MainWindow::end_find_user_action() {
  if (!find_scan_.user_action_open) {
    return;
  }
  find_scan_.user_action_open = false;
  if (auto buf = buffer()) {
    buf->end_user_action();
  }
}

void MainWindow::cancel_find_scan() {
  // The open document is not edited until the detached buffer is swapped
  // in. Cancel before that drops the copy. There is no half-applied
  // erase to roll back, and the undo stack stays as it was.
  if (!find_scan_.commit_swapped) {
    discard_commit_swap();
    abandon_staged_replace();
  }
  const bool parked = find_scan_.commit_parked;
  find_scan_.cancel = true;
  find_scan_.commit_applied = false;
  find_idle_.disconnect();
  end_find_user_action();
  if (parked && view_parked_) {
    unpark_document_view();
  }
  bytes_frozen_ = false;
  refresh_dirty_from_buffer();
  find_scan_.commit_parked = false;
  find_scan_.active = false;
  find_scan_.dlg = nullptr;
  find_scan_.finishing = false;
  if (status_find_.get_text().find("Replacing") == 0) {
    set_find_count(-1, false);
  }
  if (!find_scan_.commit_swapped) {
    restore_source_features();
  }
  update_title();
  update_undo_redo_sensitivity();
}

void MainWindow::on_find_dialog_hidden() {
  cancel_find_scan();
  clear_find_highlights();
  find_highlights_on_ = false;
  set_find_count(-1, false);
  // The selection-only range and the extend anchor belong to the dialog
  // that just closed. Find Next must not keep searching that hidden range.
  // Extend is a dialog mode. It does not stay latched after the dialog
  // is gone. Search Selection Only stays so F3 can still say when nothing
  // is selected; a selection that is only the match just found is not
  // reused as the range.
  clear_selection_only_range();
  clear_extend_anchor();
  find_opts_.extend_selection = false;
}

bool MainWindow::confirm_huge_undo(std::size_t bytes) {
  if (const char* choice = test_huge_undo_choice()) {
    return std::strcmp(choice, "allow") == 0;
  }
  if (test_mode()) {
    return true;
  }
  Gtk::MessageDialog dlg(
      find_scan_.dlg ? static_cast<Gtk::Window&>(*find_scan_.dlg)
                     : static_cast<Gtk::Window&>(*this),
      "Replace All would store a very large undo record.", false,
      Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_NONE, true);
  dlg.set_title("Replace All would store a very large undo record.");
  dlg.set_secondary_text(
      "Continuing keeps about " + format_bytes(bytes) +
      " so the replacement can be undone. Continue?");
  dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dlg.add_button("_Replace", Gtk::RESPONSE_ACCEPT);
  dlg.set_default_response(Gtk::RESPONSE_CANCEL);
  return run_window_modal(dlg) == Gtk::RESPONSE_ACCEPT;
}

void MainWindow::finish_find_scan(bool show_result) {
  if (find_scan_.finishing) {
    return;
  }
  if (!find_scan_.commit_swapped) {
    discard_commit_swap();
    abandon_staged_replace();
    if (source_features_suspended_) {
      restore_source_features();
    }
  }
  find_scan_.finishing = true;
  find_idle_.disconnect();
  end_find_user_action();

  auto buf = buffer();
  const bool cancelled = find_scan_.cancel;
  const int count = find_scan_.count;
  const bool capped = find_scan_.capped;
  const auto kind = find_scan_.kind;
  FindReplaceDialog* dlg = find_scan_.dlg;

  if (kind == FindScan::Kind::FindAll && buf && find_scan_.select_start >= 0) {
    auto a = buf->get_iter_at_offset(find_scan_.select_start);
    auto b = buf->get_iter_at_offset(find_scan_.select_end);
    buf->select_range(a, b);
    text_view_.scroll_to(a);
    update_cursor_status();
  }
  if (kind == FindScan::Kind::FindAll) {
    set_find_count(count, capped);
  } else if (kind == FindScan::Kind::ReplaceAll) {
    // "Replacing… N%" belongs to the scan. The result dialog, if any,
    // names the count; the status slot goes back to empty.
    set_find_count(-1, false);
  }

  find_scan_.active = false;
  find_scan_.dlg = nullptr;
  // The result dialog runs its own loop. Drop "Replacing… 100%" before
  // that loop, so the title is the document name while it is open.
  update_title();

  const auto alive = alive_;
  if (show_result && !cancelled && dlg != nullptr && !test_mode()) {
    if (kind == FindScan::Kind::FindAll) {
      Glib::ustring message =
          "Found " + std::to_string(count) + (count == 1 ? " match." : " matches.");
      if (capped) {
        message = "Highlighted the first " + std::to_string(count) +
                  " matches. The document has more.";
      }
      Gtk::MessageDialog info(*dlg, message, false, Gtk::MESSAGE_INFO,
                              Gtk::BUTTONS_OK, true);
      run_window_modal(info);
    } else if (kind == FindScan::Kind::ReplaceAll) {
      Gtk::MessageDialog info(
          *dlg,
          "Replaced " + std::to_string(count) +
              (count == 1 ? " occurrence." : " occurrences."),
          false, Gtk::MESSAGE_INFO, Gtk::BUTTONS_OK, true);
      info.set_title("Replace All");
      run_window_modal(info);
    }
  }
  if (!*alive) {
    return;
  }
  find_scan_.finishing = false;
  update_undo_redo_sensitivity();
  update_status();
  update_title();
  if (kind == FindScan::Kind::FindAll) {
    // update_status does not touch the match label; put it back if a
    // cursor update ran above. set_find_count is idempotent.
    set_find_count(count, capped);
  }
}

MainWindow::SearchStep MainWindow::step_search(bool backward, int& cursor_off,
                                               int& match_start,
                                               int& match_end) {
  auto buf = buffer();
  if (!buf || find_scan_.opts.search_for.empty()) {
    return SearchStep::Miss;
  }
  Gtk::TextIter range_begin, range_end;
  if (!get_search_bounds(find_scan_.opts, range_begin, range_end)) {
    return SearchStep::Miss;
  }
  const auto flags = search_flags(find_scan_.opts);
  const int limit = std::max(1, find_chunk_size());
  Gtk::TextIter cursor = buf->get_iter_at_offset(cursor_off);
  if (cursor < range_begin) {
    cursor = range_begin;
  }
  if (cursor > range_end) {
    cursor = range_end;
  }
  int scanned = 0;
  int previous = -1;
  while (scanned < limit) {
    if (find_scan_.cancel) {
      find_scan_.slice_steps = scanned;
      return SearchStep::Miss;
    }
    ++scanned;
    Gtk::TextIter ms, me;
    bool found = false;
    const bool vbreaks = has_virtual_breaks(buf);
    if (backward) {
      found = vbreaks
                  ? search_with_virtual_breaks(
                        buf, cursor, range_begin, find_scan_.opts.search_for,
                        find_scan_.opts.case_sensitive, true, ms, me)
                  : cursor.backward_search(find_scan_.opts.search_for, flags,
                                           ms, me, range_begin);
    } else {
      found = vbreaks
                  ? search_with_virtual_breaks(
                        buf, cursor, range_end, find_scan_.opts.search_for,
                        find_scan_.opts.case_sensitive, false, ms, me)
                  : cursor.forward_search(find_scan_.opts.search_for, flags, ms,
                                          me, range_end);
    }
    if (!found) {
      find_scan_.slice_steps = scanned;
      cursor_off = cursor.get_offset();
      return SearchStep::Miss;
    }
    const bool in_range = !find_scan_.opts.search_selection_only ||
                          (ms >= range_begin && me <= range_end);
    const bool word_ok =
        !find_scan_.opts.entire_word || is_entire_word(ms, me);
    if (in_range && word_ok) {
      match_start = ms.get_offset();
      match_end = me.get_offset();
      find_scan_.slice_steps = scanned;
      cursor_off = cursor.get_offset();
      return SearchStep::Hit;
    }
    if (backward) {
      cursor = ms;
      if (!cursor.backward_char()) {
        find_scan_.slice_steps = scanned;
        cursor_off = cursor.get_offset();
        return SearchStep::Miss;
      }
    } else {
      cursor = me;
      if (ms == me && !cursor.forward_char()) {
        find_scan_.slice_steps = scanned;
        cursor_off = cursor.get_offset();
        return SearchStep::Miss;
      }
    }
    const int at = cursor.get_offset();
    if (at == previous) {
      find_scan_.slice_steps = scanned;
      cursor_off = at;
      return SearchStep::Miss;
    }
    previous = at;
    cursor_off = at;
  }
  find_scan_.slice_steps = scanned;
  return SearchStep::Yield;
}

bool MainWindow::pump_find_highlight() {
  if (!find_scan_.active || find_scan_.cancel) {
    finish_find_scan(false);
    return false;
  }
  auto buf = buffer();
  if (!buf) {
    finish_find_scan(false);
    return false;
  }
  Gtk::TextIter range_begin, range_end;
  if (!get_search_bounds(find_scan_.opts, range_begin, range_end)) {
    finish_find_scan(true);
    return false;
  }
  const bool backward = find_scan_.opts.search_backwards;
  if (!find_scan_.started) {
    find_scan_.started = true;
    find_scan_.cursor_off =
        backward ? range_end.get_offset() : range_begin.get_offset();
    clear_find_highlights();
    find_highlights_on_ = false;
    find_scan_.select_start = -1;
  }

  const int cap = max_find_hits();
  const int chunk = find_chunk_size();
  int cursor_off = find_scan_.cursor_off;
  for (int n = 0; n < chunk; ++n) {
    if (find_scan_.count >= cap) {
      int extra_s = 0;
      int extra_e = 0;
      int peek = cursor_off;
      const SearchStep extra =
          step_search(backward, peek, extra_s, extra_e);
      if (extra == SearchStep::Yield) {
        find_scan_.cursor_off = peek;
        return true;
      }
      if (extra == SearchStep::Hit) {
        find_scan_.capped = true;
      }
      find_scan_.cursor_off = cursor_off;
      finish_find_scan(true);
      return false;
    }
    int ms = 0;
    int me = 0;
    const SearchStep step = step_search(backward, cursor_off, ms, me);
    if (step == SearchStep::Yield) {
      find_scan_.cursor_off = cursor_off;
      return true;
    }
    if (step != SearchStep::Hit) {
      find_scan_.cursor_off = cursor_off;
      finish_find_scan(true);
      return false;
    }
    if (find_tag_) {
      buf->apply_tag(find_tag_, buf->get_iter_at_offset(ms),
                     buf->get_iter_at_offset(me));
      find_highlights_on_ = true;
    }
    if (find_scan_.select_start < 0) {
      // First hit in search order: the last match when searching backward.
      find_scan_.select_start = ms;
      find_scan_.select_end = me;
    }
    ++find_scan_.count;
    if (backward) {
      // The next backward search must start at this match. Starting one
      // character earlier hides a match that ends at match_start, so
      // adjacent hits such as the letters in "aaaa" are skipped.
      if (ms == me) {
        Gtk::TextIter next = buf->get_iter_at_offset(ms);
        if (!next.backward_char()) {
          find_scan_.cursor_off = next.get_offset();
          finish_find_scan(true);
          return false;
        }
        cursor_off = next.get_offset();
      } else {
        cursor_off = ms;
      }
    } else {
      Gtk::TextIter next = buf->get_iter_at_offset(me);
      if (ms == me && !next.forward_char()) {
        find_scan_.cursor_off = next.get_offset();
        finish_find_scan(true);
        return false;
      }
      cursor_off = next.get_offset();
    }
  }
  find_scan_.cursor_off = cursor_off;
  return true;
}

bool MainWindow::pump_replace() {
  if (!find_scan_.active || find_scan_.cancel) {
    finish_find_scan(false);
    return false;
  }
  auto buf = buffer();
  if (!buf || find_scan_.opts.search_for.empty()) {
    finish_find_scan(true);
    return false;
  }

  const std::size_t per = find_scan_.opts.search_for.bytes() +
                          find_scan_.opts.replace_with.bytes();
  const std::size_t limit = huge_undo_limit();

  if (find_scan_.counting) {
    Gtk::TextIter range_begin, range_end;
    if (!find_scan_.started) {
      if (!get_search_bounds(find_scan_.opts, range_begin, range_end)) {
        finish_find_scan(true);
        return false;
      }
      find_scan_.started = true;
      find_scan_.cursor_off = range_begin.get_offset();
      find_scan_.count = 0;
      find_scan_.undo_bytes = 0;
    }
    const gint64 count_started = g_get_monotonic_time();
    auto note_count = [&]() {
      const int total = std::max(1, buf->get_char_count());
      int pct = static_cast<int>(
          (static_cast<long long>(find_scan_.cursor_off) * 20) / total);
      if (pct < 1 && find_scan_.cursor_off > 0) {
        pct = 1;
      }
      if (pct > 20) {
        pct = 20;
      }
      set_replace_progress(pct);
    };
    const int chunk = find_chunk_size();
    int cursor_off = find_scan_.cursor_off;
    for (int n = 0; n < chunk; ++n) {
      int ms = 0;
      int me = 0;
      const SearchStep step = step_search(false, cursor_off, ms, me);
      if (step == SearchStep::Yield) {
        find_scan_.cursor_off = cursor_off;
        note_count();
        return true;
      }
      if (step != SearchStep::Hit) {
        const std::size_t estimated = find_scan_.undo_bytes;
        find_scan_.counting = false;
        find_scan_.started = false;
        find_scan_.cursor_off = 0;
        find_scan_.count = 0;
        if (estimated >= limit && limit > 0 && !find_scan_.huge_confirmed) {
          find_idle_.disconnect();
          if (!confirm_huge_undo(estimated) || find_scan_.cancel) {
            finish_find_scan(false);
            return false;
          }
          find_idle_ = Glib::signal_idle().connect(
              sigc::mem_fun(*this, &MainWindow::on_find_idle),
              kResponsivePriority);
          return false;
        }
        return true;
      }
      find_scan_.undo_bytes += per;
      ++find_scan_.count;
      if (find_scan_.undo_bytes >= limit && limit > 0 &&
          !find_scan_.huge_confirmed) {
        const std::size_t estimated = find_scan_.undo_bytes;
        find_scan_.counting = false;
        find_scan_.started = false;
        find_scan_.count = 0;
        find_idle_.disconnect();
        if (!confirm_huge_undo(estimated) || find_scan_.cancel) {
          finish_find_scan(false);
          return false;
        }
        find_idle_ = Glib::signal_idle().connect(
            sigc::mem_fun(*this, &MainWindow::on_find_idle),
            kResponsivePriority);
        return false;
      }
      Gtk::TextIter next = buf->get_iter_at_offset(me);
      if (ms == me && !next.forward_char()) {
        find_scan_.counting = false;
        find_scan_.started = false;
        find_scan_.count = 0;
        note_count();
        return true;
      }
      cursor_off = next.get_offset();
      if (g_get_monotonic_time() - count_started > kReplaceSliceUs) {
        find_scan_.cursor_off = cursor_off;
        note_count();
        return true;
      }
    }
    find_scan_.cursor_off = cursor_off;
    note_count();
    return true;
  }

  // Nothing is written into the buffer until the replacement text is
  // finished. Cancel before that leaves the document unchanged. A large
  // commit is sliced inside one user action; a small one is a single edit.
  const gint64 slice_start = g_get_monotonic_time();
  if (!find_scan_.mode_chosen) {
    Gtk::TextIter range_begin, range_end;
    if (!get_search_bounds(find_scan_.opts, range_begin, range_end)) {
      finish_find_scan(true);
      return false;
    }
    find_scan_.mode_chosen = true;
    find_scan_.replace_start = range_begin.get_offset();
    find_scan_.replace_end = range_end.get_offset();
    find_scan_.literal =
        !find_scan_.opts.entire_word && !has_virtual_breaks(buf);
    set_replace_progress(0);
  }

  if (!find_scan_.literal && !find_scan_.collected) {
    if (!find_scan_.started) {
      Gtk::TextIter range_begin, range_end;
      if (!get_search_bounds(find_scan_.opts, range_begin, range_end)) {
        finish_find_scan(true);
        return false;
      }
      find_scan_.started = true;
      find_scan_.cursor_off = range_begin.get_offset();
      find_scan_.replace_start = range_begin.get_offset();
      find_scan_.replace_end = range_end.get_offset();
      find_scan_.count = 0;
      find_scan_.hits.clear();
    }
    const int chunk = find_chunk_size();
    int cursor_off = find_scan_.cursor_off;
    for (int n = 0; n < chunk; ++n) {
      int ms = 0;
      int me = 0;
      const SearchStep step = step_search(false, cursor_off, ms, me);
      if (step == SearchStep::Yield) {
        find_scan_.cursor_off = cursor_off;
        return true;
      }
      if (step != SearchStep::Hit) {
        find_scan_.collected = true;
        find_scan_.cursor_off = cursor_off;
        return true;
      }
      find_scan_.hits.emplace_back(ms, me);
      ++find_scan_.count;
      Gtk::TextIter next = buf->get_iter_at_offset(me);
      if (ms == me && !next.forward_char()) {
        find_scan_.collected = true;
        return true;
      }
      cursor_off = next.get_offset();
    }
    find_scan_.cursor_off = cursor_off;
    return true;
  }

  if (find_scan_.cancel) {
    finish_find_scan(false);
    return false;
  }
  if (!find_scan_.extracted) {
    if (!extract_replace_text(slice_start)) {
      return find_scan_.active;
    }
  }
  if (find_scan_.cancel) {
    finish_find_scan(false);
    return false;
  }
  if (!find_scan_.build_done) {
    // A non-ASCII case fold, or Match Entire Words, needs the hits the
    // iterator search already collected. Everything else is one byte scan.
    const bool byte_scan =
        find_scan_.literal &&
        literal_replace_possible(find_scan_.opts, find_scan_.hay) &&
        find_scan_.hits.empty();
    const bool done = byte_scan ? build_literal_replacement(slice_start)
                                : build_hit_replacement(slice_start);
    if (!done) {
      return find_scan_.active;
    }
    // The text is ready. Yield once so Cancel, Escape, and a progress
    // paint run before the buffer changes. The next idle commits.
    return true;
  }
  if (find_scan_.cancel) {
    finish_find_scan(false);
    return false;
  }

  const int count = find_scan_.count;
  if (count > 0) {
    const bool heavy =
        find_scan_.built.size() > 32u * 1024u ||
        (find_scan_.replace_end - find_scan_.replace_start) > 8000;
    if (heavy) {
      if (pump_replace_commit()) {
        return true;
      }
      if (!find_scan_.active || find_scan_.cancel) {
        return false;
      }
    } else {
      set_replace_progress(100);
      apply_bulk_replace(find_scan_.replace_start, find_scan_.replace_end,
                         Glib::ustring(find_scan_.built));
    }
  }
  find_scan_.hits.clear();
  find_scan_.hay.clear();
  find_scan_.folded_hay.clear();
  find_scan_.built.clear();
  find_scan_.commit_kinds.clear();
  finish_find_scan(true);
  return false;
}

bool MainWindow::pump_replace_commit() {
  auto live = buffer();
  if (!live) {
    finish_find_scan(false);
    return false;
  }
  if (find_scan_.cancel) {
    cancel_find_scan();
    return false;
  }
  const gint64 slice_start = g_get_monotonic_time();
  auto expired = [&](bool did) {
    return did && g_get_monotonic_time() - slice_start > kReplaceSliceUs;
  };

  if (!find_scan_.commit_started) {
    find_scan_.commit_started = true;
    const int span = find_scan_.replace_end - find_scan_.replace_start;
    const bool park = !view_parked_ &&
                      (span > 4000 || find_scan_.built.size() > 4000);
    if (park) {
      park_document_view();
      find_scan_.commit_parked = true;
    }
    // Remember the document we will put back on Undo, before line notes
    // rewrite the per-line endings.
    stage_replace_undo();
    const int old_nl = static_cast<int>(
        count_newlines(find_scan_.hay.data(), find_scan_.hay.size()));
    const int new_nl = static_cast<int>(
        count_newlines(find_scan_.built.data(), find_scan_.built.size()));
    std::vector<char> updated_kinds;
    if (!source_lines_.empty() && !find_scan_.hits.empty()) {
      updated_kinds = compute_replaced_kinds(live, find_scan_.hits,
                                             find_scan_.opts.replace_with);
    }
    find_scan_.commit_keep =
        !source_lines_.empty() && (old_nl == new_nl || !updated_kinds.empty());
    if (find_scan_.commit_keep) {
      snapshot_endings();
      find_scan_.commit_kinds =
          !updated_kinds.empty() ? std::move(updated_kinds) : ending_kinds();
      std::size_t vb = 0;
      for (char k : find_scan_.commit_kinds) {
        if (k == 'v') {
          ++vb;
        }
      }
      virtual_breaks_ = vb;
      ending_restore_ = true;
    } else if (!source_lines_.empty()) {
      source_lines_.clear();
      clear_ending_history();
    }
    // Highlighting, bracket matching, and search tags stay off while the
    // replacement is built and swapped. They come back on a later idle.
    suspend_source_features();
    commit_swap_buffer_ = Gsv::Buffer::create();
    commit_swap_buffer_->set_highlight_syntax(false);
    commit_swap_buffer_->set_highlight_matching_brackets(false);
    commit_swap_buffer_->set_max_undo_levels(0);
    try {
      commit_swap_buffer_->begin_not_undoable_action();
      commit_swap_undo_open_ = true;
    } catch (const std::bad_alloc&) {
      finish_find_scan(false);
      return false;
    }
    commit_swap_font_ = commit_swap_buffer_->create_tag("lunduke-editor-font");
    commit_swap_font_->property_font_desc() = font_desc_;
    find_scan_.commit_prefix_off = 0;
    find_scan_.commit_suffix_off = find_scan_.replace_end;
    find_scan_.commit_byte = 0;
    find_scan_.commit_run = 0;
    find_scan_.commit_saw_long = false;
    bytes_frozen_ = true;
    set_replace_progress(96);
  }

#ifdef LUNDUKE_EDIT_TEST_HOOKS
  auto hook_pause = [&](const char* phase) {
    if (find_scan_.commit_hook_paused) {
      return false;
    }
    const char* step = g_getenv("LUNDUKE_EDIT_TEST_COMMIT_STEP");
    if (step == nullptr || std::strcmp(step, phase) != 0) {
      return false;
    }
    find_scan_.commit_hook_paused = true;
    return true;
  };
#endif

  // The attached GtkSourceBuffer is not edited here. delete-range on it
  // runs GtkSourceUndoManagerDefault::delete_range_cb, which copies the
  // slice with gtk_text_buffer_get_slice, and then the btree delete in
  // gtk_source_buffer_real_delete_range. One 1,024-character erase of a
  // 12 MB buffer has taken about 1.9 s of CPU. The pieces below go into
  // a detached buffer with highlighting, brackets, and undo recording
  // off, and each piece stops on the wall clock.
  if (!find_scan_.commit_erased) {
#ifdef LUNDUKE_EDIT_TEST_HOOKS
    if (hook_pause("erase")) {
      set_replace_progress(96);
      return true;
    }
#endif
    bool did = false;
    while (find_scan_.commit_prefix_off < find_scan_.replace_start) {
      if (expired(did)) {
        set_replace_progress(96);
        return true;
      }
      const int n =
          std::min(2048, find_scan_.replace_start - find_scan_.commit_prefix_off);
      const auto slice =
          live->get_iter_at_offset(find_scan_.commit_prefix_off)
              .get_text(live->get_iter_at_offset(find_scan_.commit_prefix_off + n));
      if (!insert_commit_piece(slice)) {
        finish_find_scan(false);
        return false;
      }
      find_scan_.commit_prefix_bytes += slice.bytes();
      find_scan_.commit_prefix_nl += count_newlines(slice.data(), slice.bytes());
      find_scan_.commit_prefix_non_bmp +=
          count_non_bmp(slice.data(), slice.bytes());
      find_scan_.commit_prefix_off += n;
      did = true;
    }
    find_scan_.commit_erased = true;
    find_scan_.commit_hook_paused = false;
    if (expired(did)) {
      set_replace_progress(97);
      return true;
    }
  }

  if (!find_scan_.commit_inserted) {
#ifdef LUNDUKE_EDIT_TEST_HOOKS
    if (hook_pause("insert")) {
      set_replace_progress(97);
      return true;
    }
#endif
    bool did = false;
    const std::string& built = find_scan_.built;
    while (find_scan_.commit_byte < built.size()) {
      if (expired(did)) {
        const int pct =
            97 + static_cast<int>((find_scan_.commit_byte * 2) /
                                  std::max<std::size_t>(built.size(), 1));
        set_replace_progress(std::min(pct, 99));
        return true;
      }
      std::size_t n = std::min<std::size_t>(
          4u * 1024u, built.size() - find_scan_.commit_byte);
      while (n > 0 && find_scan_.commit_byte + n < built.size() &&
             (static_cast<unsigned char>(built[find_scan_.commit_byte + n]) &
              0xC0) == 0x80) {
        --n;
      }
      if (n == 0) {
        n = 1;
      }
      const Glib::ustring piece(built.data() + find_scan_.commit_byte,
                                built.data() + find_scan_.commit_byte + n);
      if (!insert_commit_piece(piece)) {
        finish_find_scan(false);
        return false;
      }
      find_scan_.commit_byte += n;
      did = true;
    }
    const int doc_end = live->get_char_count();
    while (find_scan_.commit_suffix_off < doc_end) {
      if (expired(did)) {
        set_replace_progress(99);
        return true;
      }
      const int n = std::min(2048, doc_end - find_scan_.commit_suffix_off);
      const auto slice =
          live->get_iter_at_offset(find_scan_.commit_suffix_off)
              .get_text(live->get_iter_at_offset(find_scan_.commit_suffix_off + n));
      if (!insert_commit_piece(slice)) {
        finish_find_scan(false);
        return false;
      }
      find_scan_.commit_suffix_bytes += slice.bytes();
      find_scan_.commit_suffix_nl += count_newlines(slice.data(), slice.bytes());
      find_scan_.commit_suffix_non_bmp +=
          count_non_bmp(slice.data(), slice.bytes());
      find_scan_.commit_suffix_off += n;
      did = true;
    }
    find_scan_.commit_inserted = true;
    find_scan_.commit_hook_paused = false;
    if (expired(did)) {
      set_replace_progress(99);
      return true;
    }
  }

  if (!find_scan_.commit_lines_noted) {
    const bool keep =
        find_scan_.commit_keep && commit_swap_buffer_ &&
        static_cast<int>(find_scan_.commit_kinds.size()) ==
            commit_swap_buffer_->get_line_count();
    if (!keep) {
      if (!source_lines_.empty()) {
        source_lines_.clear();
        clear_ending_history();
      }
      find_scan_.commit_lines_noted = true;
    } else {
      if (find_scan_.commit_line_at == 0) {
        source_lines_.clear();
        source_lines_.reserve(find_scan_.commit_kinds.size() + 1);
      }
      bool noted = false;
      const auto& kinds = find_scan_.commit_kinds;
      while (find_scan_.commit_line_at < kinds.size()) {
        if (noted && g_get_monotonic_time() - slice_start > kReplaceSliceUs) {
          set_replace_progress(99);
          return true;
        }
        const std::size_t end = std::min(
            kinds.size(),
            find_scan_.commit_line_at + static_cast<std::size_t>(8192));
        for (; find_scan_.commit_line_at < end; ++find_scan_.commit_line_at) {
          SourceLine line;
          line.kind = kinds[find_scan_.commit_line_at];
          source_lines_.push_back(std::move(line));
        }
        noted = true;
#ifdef LUNDUKE_EDIT_TEST_HOOKS
        if (const char* step = g_getenv("LUNDUKE_EDIT_TEST_COMMIT_STEP")) {
          if (std::strcmp(step, "line") == 0) {
            set_replace_progress(99);
            return true;
          }
        }
#endif
      }
      if (!source_lines_.empty() && source_lines_.back().kind != 0) {
        SourceLine phantom;
        phantom.kind = 0;
        source_lines_.push_back(std::move(phantom));
      }
      find_scan_.commit_lines_noted = true;
      if (expired(noted)) {
        set_replace_progress(99);
        return true;
      }
    }
  }

  if (!find_scan_.commit_swapped) {
    if (!commit_swap_buffer_) {
      finish_find_scan(false);
      return false;
    }
    if (commit_swap_undo_open_) {
      try {
        commit_swap_buffer_->end_not_undoable_action();
      } catch (...) {
      }
      commit_swap_undo_open_ = false;
    }
    commit_swap_buffer_->set_max_undo_levels(100);
    auto previous = doc_buffer_;
    remember_replace_undo(previous);
    seeding_ = true;
    history_replay_ = true;
    adopt_document_buffer(commit_swap_buffer_);
    commit_swap_buffer_.reset();
    commit_swap_font_.reset();
    if (auto neu = buffer()) {
      const int caret = std::min(find_scan_.replace_start, neu->get_char_count());
      neu->place_cursor(neu->get_iter_at_offset(caret));
    }
    seeding_ = false;
    find_scan_.commit_swapped = true;
    utf8_bytes_ = find_scan_.commit_prefix_bytes + find_scan_.built.size() +
                  find_scan_.commit_suffix_bytes;
    newline_count_ =
        find_scan_.commit_prefix_nl +
        count_newlines(find_scan_.built.data(), find_scan_.built.size()) +
        find_scan_.commit_suffix_nl;
    non_bmp_chars_ =
        find_scan_.commit_prefix_non_bmp +
        count_non_bmp(find_scan_.built.data(), find_scan_.built.size()) +
        find_scan_.commit_suffix_non_bmp;
    // The previous document's ending stack lives in the undo entry.
    // Edits on this buffer start their own.
    clear_ending_history();
    if (find_scan_.commit_saw_long) {
      note_line_length(kLongLineChars);
      force_wrap_off();
    }
    if (auto neu = buffer(); neu && neu != save_buffer_ && !neu->get_modified()) {
      neu->set_modified(true);
    }
    history_replay_ = false;
  }

  ending_restore_ = false;
  // Unpark while the status is still held, so the attach cannot publish
  // a cleared label or a size from a buffer the user has not seen yet.
  if (find_scan_.commit_parked && view_parked_) {
    unpark_document_view();
  }
  bytes_frozen_ = false;
  find_scan_.commit_parked = false;
  find_scan_.commit_applied = false;
  clear_find_highlights();
  if (find_scan_.commit_saw_long) {
    sync_long_line_window();
  }
  if (source_feature_idle_.empty()) {
    source_feature_idle_ = Glib::signal_idle().connect([this]() {
      restore_source_features();
      return false;
    });
  }
  set_replace_progress(100);
  update_undo_redo_sensitivity();
  refresh_dirty_from_buffer();
  update_status();
  return false;
}

bool MainWindow::extract_replace_text(gint64 slice_start_us) {
  auto buf = buffer();
  if (!buf) {
    finish_find_scan(false);
    return false;
  }
  if (!find_scan_.extract_started) {
    find_scan_.extract_started = true;
    find_scan_.extract_off = find_scan_.replace_start;
    find_scan_.hay.clear();
    const int span = std::max(0, find_scan_.replace_end - find_scan_.replace_start);
    find_scan_.hay.reserve(static_cast<std::size_t>(span));
  }
  const int end = find_scan_.replace_end;
  int produced = 0;
  while (find_scan_.extract_off < end) {
    if (produced >= kReplaceSliceBytes ||
        (produced > 0 &&
         g_get_monotonic_time() - slice_start_us > kReplaceSliceUs)) {
      const int span = std::max(1, end - find_scan_.replace_start);
      const int done = find_scan_.extract_off - find_scan_.replace_start;
      set_replace_progress(20 + (done * 25) / span);
      return false;
    }
    const int next = std::min(end, find_scan_.extract_off + 8192);
    const auto slice = buf->get_iter_at_offset(find_scan_.extract_off)
                           .get_text(buf->get_iter_at_offset(next));
    find_scan_.hay.append(slice.data(), slice.bytes());
    produced += next - find_scan_.extract_off;
    find_scan_.extract_off = next;
  }
  find_scan_.extracted = true;
  set_replace_progress(45);
  return true;
}

bool MainWindow::literal_replace_possible(const FindOptions& opts,
                                          const std::string& hay) const {
  if (opts.entire_word || has_virtual_breaks(doc_buffer_)) {
    return false;
  }
  if (opts.case_sensitive) {
    return true;
  }
  auto ascii = [](const char* data, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
      if (static_cast<unsigned char>(data[i]) >= 128) {
        return false;
      }
    }
    return true;
  };
  return ascii(hay.data(), hay.size()) &&
         ascii(opts.search_for.data(), opts.search_for.bytes()) &&
         ascii(opts.replace_with.data(), opts.replace_with.bytes());
}

bool MainWindow::build_literal_replacement(gint64 slice_start_us) {
  if (find_scan_.needle.empty() && find_scan_.scan_at == 0 &&
      find_scan_.built.empty()) {
    find_scan_.needle.assign(find_scan_.opts.search_for.data(),
                             find_scan_.opts.search_for.bytes());
    find_scan_.replacement.assign(find_scan_.opts.replace_with.data(),
                                  find_scan_.opts.replace_with.bytes());
    find_scan_.built.clear();
    find_scan_.built.reserve(find_scan_.hay.size() +
                             find_scan_.replacement.size());
    find_scan_.count = 0;
    find_scan_.scan_at = 0;
    if (!find_scan_.opts.case_sensitive) {
      find_scan_.folded_hay.resize(find_scan_.hay.size());
      for (std::size_t i = 0; i < find_scan_.hay.size(); ++i) {
        find_scan_.folded_hay[i] =
            static_cast<char>(g_ascii_tolower(find_scan_.hay[i]));
      }
      find_scan_.folded_needle.resize(find_scan_.needle.size());
      for (std::size_t i = 0; i < find_scan_.needle.size(); ++i) {
        find_scan_.folded_needle[i] =
            static_cast<char>(g_ascii_tolower(find_scan_.needle[i]));
      }
    }
  }
  if (find_scan_.needle.empty()) {
    find_scan_.built = find_scan_.hay;
    find_scan_.count = 0;
    find_scan_.build_done = true;
    return true;
  }
  const std::string& hay = find_scan_.hay;
  const std::string& scan_hay =
      find_scan_.opts.case_sensitive ? hay : find_scan_.folded_hay;
  const std::string& scan_needle =
      find_scan_.opts.case_sensitive ? find_scan_.needle
                                    : find_scan_.folded_needle;
  const std::size_t slice_from = find_scan_.scan_at;
  while (find_scan_.scan_at <= hay.size()) {
    const std::size_t scanned = find_scan_.scan_at - slice_from;
    if (find_scan_.scan_at < hay.size() &&
        (scanned >= static_cast<std::size_t>(kReplaceSliceBytes) ||
         (scanned > 0 &&
          g_get_monotonic_time() - slice_start_us > kReplaceSliceUs))) {
      const int pct =
          45 + static_cast<int>((find_scan_.scan_at * 50) /
                                std::max<std::size_t>(hay.size(), 1));
      set_replace_progress(pct);
      return false;
    }
    const std::size_t found = scan_hay.find(scan_needle, find_scan_.scan_at);
    if (found == std::string::npos) {
      find_scan_.built.append(hay, find_scan_.scan_at, std::string::npos);
      find_scan_.scan_at = hay.size();
      break;
    }
    find_scan_.built.append(hay, find_scan_.scan_at, found - find_scan_.scan_at);
    find_scan_.built.append(find_scan_.replacement);
    find_scan_.scan_at = found + find_scan_.needle.size();
    ++find_scan_.count;
    if (find_scan_.needle.empty()) {
      break;
    }
  }
  find_scan_.build_done = true;
  set_replace_progress(95);
  return true;
}

bool MainWindow::build_hit_replacement(gint64 slice_start_us) {
  if (find_scan_.hits.empty()) {
    find_scan_.built.clear();
    find_scan_.count = 0;
    find_scan_.build_done = true;
    return true;
  }
  if (find_scan_.replacement.empty() && find_scan_.byte_at == 0 &&
      find_scan_.char_at == 0 && find_scan_.built.empty()) {
    find_scan_.replacement.assign(find_scan_.opts.replace_with.data(),
                                  find_scan_.opts.replace_with.bytes());
    find_scan_.char_at = find_scan_.replace_start;
    find_scan_.byte_at = 0;
    find_scan_.hit_i = 0;
    find_scan_.count = 0;
    find_scan_.built.reserve(find_scan_.hay.size() +
                             find_scan_.hits.size() *
                                 find_scan_.replacement.size());
  }
  const std::string& hay = find_scan_.hay;
  const char* const base = hay.data();
  const std::size_t slice_from = find_scan_.byte_at;
  while (find_scan_.hit_i < find_scan_.hits.size()) {
    const std::size_t scanned = find_scan_.byte_at - slice_from;
    if (scanned >= static_cast<std::size_t>(kReplaceSliceBytes) ||
        (scanned > 0 &&
         g_get_monotonic_time() - slice_start_us > kReplaceSliceUs)) {
      const int pct =
          45 + static_cast<int>((find_scan_.hit_i * 50) /
                                std::max<std::size_t>(find_scan_.hits.size(), 1));
      set_replace_progress(pct);
      return false;
    }
    const auto& hit = find_scan_.hits[find_scan_.hit_i];
    if (hit.first > find_scan_.char_at) {
      const char* from = base + find_scan_.byte_at;
      const char* to =
          g_utf8_offset_to_pointer(from, hit.first - find_scan_.char_at);
      find_scan_.built.append(from, static_cast<std::size_t>(to - from));
      find_scan_.byte_at = static_cast<std::size_t>(to - base);
      find_scan_.char_at = hit.first;
    }
    find_scan_.built.append(find_scan_.replacement);
    if (hit.second > find_scan_.char_at) {
      const char* from = base + find_scan_.byte_at;
      const char* to =
          g_utf8_offset_to_pointer(from, hit.second - find_scan_.char_at);
      find_scan_.byte_at = static_cast<std::size_t>(to - base);
      find_scan_.char_at = hit.second;
    }
    ++find_scan_.count;
    ++find_scan_.hit_i;
  }
  if (find_scan_.char_at < find_scan_.replace_end) {
    const char* from = base + find_scan_.byte_at;
    const char* to = g_utf8_offset_to_pointer(
        from, find_scan_.replace_end - find_scan_.char_at);
    find_scan_.built.append(from, static_cast<std::size_t>(to - from));
    find_scan_.char_at = find_scan_.replace_end;
  }
  find_scan_.build_done = true;
  set_replace_progress(95);
  return true;
}

void MainWindow::set_replace_progress(int pct) {
  if (pct < 0) {
    pct = 0;
  }
  if (pct > 100) {
    pct = 100;
  }
  // Counting occupies 0–20. Later passes must not rewind that number
  // when their own scale starts lower.
  if (find_scan_.progress_pct >= 0 && pct < find_scan_.progress_pct) {
    return;
  }
  if (pct == find_scan_.progress_pct) {
    return;
  }
  find_scan_.progress_pct = pct;
  status_find_.set_text("Replacing… " + std::to_string(pct) + "%");
  status_find_frame_.show();
  update_title();
}

bool MainWindow::on_find_idle() {
  if (!find_scan_.active || find_scan_.finishing) {
    return false;
  }
  const gint64 t0 = g_get_monotonic_time();
  const bool again = find_scan_.kind == FindScan::Kind::ReplaceAll
                         ? pump_replace()
                         : pump_find_highlight();
  const gint64 dt = g_get_monotonic_time() - t0;
  if (dt > find_scan_.max_slice_us) {
    find_scan_.max_slice_us = dt;
  }
  return again;
}

void MainWindow::start_find_all(const FindOptions& opts, FindReplaceDialog* dlg) {
  cancel_find_scan();
  find_scan_ = FindScan{};
  find_scan_.kind = FindScan::Kind::FindAll;
  find_scan_.active = true;
  find_scan_.opts = opts;
  find_scan_.dlg = dlg;
  if (opts.search_for.empty()) {
    finish_find_scan(true);
    return;
  }
  find_idle_ = Glib::signal_idle().connect(
      sigc::mem_fun(*this, &MainWindow::on_find_idle), kResponsivePriority);
}

void MainWindow::start_replace_all(const FindOptions& opts,
                                   FindReplaceDialog* dlg) {
  cancel_find_scan();
  find_scan_ = FindScan{};
  find_scan_.kind = FindScan::Kind::ReplaceAll;
  find_scan_.active = true;
  find_scan_.opts = opts;
  find_scan_.dlg = dlg;
  if (opts.search_for.empty()) {
    finish_find_scan(true);
    return;
  }
  const std::size_t per =
      opts.search_for.bytes() + opts.replace_with.bytes();
  const std::size_t limit = huge_undo_limit();
  const std::size_t needle = std::max<std::size_t>(opts.search_for.bytes(), 1);
  const std::size_t max_matches = utf8_bytes_ / needle + 1;
  const bool maybe_huge =
      limit > 0 && per > 0 && max_matches > limit / per;
  find_scan_.counting = maybe_huge;
  // Visible before the first idle, including the counting pass, which
  // used to run to completion with an empty status line.
  set_replace_progress(0);
  // The precise count walks the buffer with text iterators and only then
  // raised the dialog, several seconds after the click. Ask first, from
  // the worst case (every needle-sized slice is a hit). The counting
  // pass still runs, and it does not ask a second time.
  if (maybe_huge) {
    std::size_t estimate = std::numeric_limits<std::size_t>::max();
    if (per == 0 || max_matches <= estimate / per) {
      estimate = max_matches * per;
    }
    if (!confirm_huge_undo(estimate)) {
      find_scan_.cancel = true;
      finish_find_scan(false);
      return;
    }
    find_scan_.huge_confirmed = true;
  }
  find_idle_ = Glib::signal_idle().connect(
      sigc::mem_fun(*this, &MainWindow::on_find_idle), kResponsivePriority);
}

void MainWindow::highlight_all_matches(const FindOptions& opts) {
  cancel_find_scan();
  find_scan_ = FindScan{};
  find_scan_.kind = FindScan::Kind::FindAll;
  find_scan_.active = true;
  find_scan_.opts = opts;
  if (opts.search_for.empty()) {
    finish_find_scan(false);
    return;
  }
  while (find_scan_.active && pump_find_highlight()) {
  }
}

MainWindow::ReplaceResult MainWindow::replace_current(const FindOptions& opts) {
  auto buf = buffer();
  if (!buf) {
    return ReplaceResult::Aborted;
  }
  auto matches_needle = [&](const Gtk::TextIter& a, const Gtk::TextIter& b) {
    return a != b && selection_matches_needle(opts, a, b) &&
           (!opts.entire_word || is_entire_word(a, b));
  };
  auto replace_span = [&](int start_off, int end_off) -> ReplaceResult {
    buf->begin_user_action();
    auto a = buf->get_iter_at_offset(start_off);
    auto b = buf->get_iter_at_offset(end_off);
    buf->erase(a, b);
    a = buf->get_iter_at_offset(start_off);
    buf->insert(a, opts.replace_with);
    buf->end_user_action();
    last_match_valid_ = false;
    update_undo_redo_sensitivity();
    const auto alive = alive_;
    const FindMatchResult next = find_match(opts, true);
    if (!*alive || next == FindMatchResult::Aborted) {
      return ReplaceResult::Aborted;
    }
    return ReplaceResult::Replaced;
  };

  Gtk::TextIter sel_a, sel_b;
  const bool have_sel =
      buf->get_selection_bounds(sel_a, sel_b) && sel_a != sel_b;
  if (have_sel && matches_needle(sel_a, sel_b)) {
    return replace_span(sel_a.get_offset(), sel_b.get_offset());
  }

  // Extend Selection grows the selection past the needle. Replace the match
  // that was found, not the grown span, and do not search again (that would
  // grow the selection further without replacing).
  if (last_match_valid_ && last_match_start_ && last_match_end_) {
    auto a = buf->get_iter_at_mark(last_match_start_);
    auto b = buf->get_iter_at_mark(last_match_end_);
    if (matches_needle(a, b)) {
      return replace_span(a.get_offset(), b.get_offset());
    }
  }

  if (opts.extend_selection && have_sel && !matches_needle(sel_a, sel_b)) {
    return ReplaceResult::Blocked;
  }

  const auto alive = alive_;
  const FindMatchResult found = find_match(opts, false);
  if (!*alive) {
    return ReplaceResult::Aborted;
  }
  if (found == FindMatchResult::Found) {
    return ReplaceResult::Found;
  }
  if (found == FindMatchResult::Aborted) {
    return ReplaceResult::Aborted;
  }
  return ReplaceResult::NotFound;
}

int MainWindow::replace_all(const FindOptions& opts) {
  if (opts.search_for.empty()) {
    return 0;
  }
  auto buf = buffer();
  const auto flags = search_flags(opts);
  Gtk::TextIter range_begin, range_end;
  if (!get_search_bounds(opts, range_begin, range_end)) {
    return 0;
  }

  // One pass builds the replacement. One buffer edit is one undo step.
  // Walking GtkTextIter for every hit is itself a long stall, so a literal
  // search scans the bytes once. Entire-word and non-ASCII case folding
  // still use the iterator search, which knows those rules.
  const int start = range_begin.get_offset();
  const int end = range_end.get_offset();
  const Glib::ustring whole = buf->get_text();
  auto is_ascii = [](const Glib::ustring& text) {
    const char* data = text.data();
    const std::size_t n = text.bytes();
    for (std::size_t i = 0; i < n; ++i) {
      if (static_cast<unsigned char>(data[i]) >= 128) {
        return false;
      }
    }
    return true;
  };
  const bool vbreaks = has_virtual_breaks(buf);
  if (!vbreaks && !opts.entire_word &&
      (opts.case_sensitive ||
       (is_ascii(opts.search_for) && is_ascii(opts.replace_with) &&
        is_ascii(whole)))) {
    const Glib::ustring slice =
        (start == 0 && end == static_cast<int>(whole.length()))
            ? whole
            : whole.substr(static_cast<Glib::ustring::size_type>(start),
                           static_cast<Glib::ustring::size_type>(end - start));
    const std::string hay(slice.data(), slice.bytes());
    const std::string needle(opts.search_for.data(), opts.search_for.bytes());
    const std::string repl(opts.replace_with.data(), opts.replace_with.bytes());
    const std::string* scan_hay = &hay;
    const std::string* scan_needle = &needle;
    std::string folded_hay;
    std::string folded_needle;
    if (!opts.case_sensitive) {
      folded_hay.resize(hay.size());
      for (std::size_t i = 0; i < hay.size(); ++i) {
        folded_hay[i] = static_cast<char>(g_ascii_tolower(hay[i]));
      }
      folded_needle.resize(needle.size());
      for (std::size_t i = 0; i < needle.size(); ++i) {
        folded_needle[i] = static_cast<char>(g_ascii_tolower(needle[i]));
      }
      scan_hay = &folded_hay;
      scan_needle = &folded_needle;
    }
    std::string out;
    out.reserve(hay.size() + repl.size());
    int count = 0;
    std::size_t pos = 0;
    while (pos <= hay.size()) {
      const std::size_t found = scan_hay->find(*scan_needle, pos);
      if (found == std::string::npos) {
        out.append(hay, pos, std::string::npos);
        break;
      }
      out.append(hay, pos, found - pos);
      out.append(repl);
      pos = found + needle.size();
      ++count;
      if (needle.empty()) {
        break;
      }
    }
    if (count == 0) {
      return 0;
    }
    apply_bulk_replace(start, end, Glib::ustring(out));
    return count;
  }

  std::vector<std::pair<int, int>> hits;
  Gtk::TextIter cursor = range_begin;
  Gtk::TextIter match_start, match_end;
  while (vbreaks ? search_with_virtual_breaks(
                       buf, cursor, range_end, opts.search_for,
                       opts.case_sensitive, false, match_start, match_end)
                 : cursor.forward_search(opts.search_for, flags, match_start,
                                         match_end, range_end)) {
    if (!opts.entire_word || is_entire_word(match_start, match_end)) {
      hits.emplace_back(match_start.get_offset(), match_end.get_offset());
    }
    cursor = match_end;
    if (match_start == match_end) {
      if (!cursor.forward_char()) {
        break;
      }
    }
  }
  if (hits.empty()) {
    return 0;
  }

  std::vector<char> updated_kinds;
  if (vbreaks) {
    updated_kinds = compute_replaced_kinds(buf, hits, opts.replace_with);
  }

  // Character offsets, walked forward once. substr() would rescan from
  // the start of the buffer on every hit.
  const char* const base = whole.data();
  const char* const range = g_utf8_offset_to_pointer(base, start);
  std::string out;
  out.reserve(static_cast<std::size_t>(std::max(0, end - start)) +
              hits.size() * opts.replace_with.bytes());
  std::size_t byte_at = static_cast<std::size_t>(range - base);
  int at = start;
  for (const auto& hit : hits) {
    if (hit.first > at) {
      const char* from = base + byte_at;
      const char* to = g_utf8_offset_to_pointer(from, hit.first - at);
      out.append(from, static_cast<std::size_t>(to - from));
      byte_at = static_cast<std::size_t>(to - base);
      at = hit.first;
    }
    out.append(opts.replace_with.data(), opts.replace_with.bytes());
    if (hit.second > at) {
      const char* from = base + byte_at;
      const char* to = g_utf8_offset_to_pointer(from, hit.second - at);
      byte_at = static_cast<std::size_t>(to - base);
      at = hit.second;
    }
  }
  if (at < end) {
    const char* from = base + byte_at;
    const char* to = g_utf8_offset_to_pointer(from, end - at);
    out.append(from, static_cast<std::size_t>(to - from));
  }
  apply_bulk_replace(start, end, Glib::ustring(out),
                     updated_kinds.empty() ? nullptr : &updated_kinds);
  return static_cast<int>(hits.size());
}

bool MainWindow::apply_bulk_replace(int start_off, int end_off,
                                    const Glib::ustring& neu,
                                    const std::vector<char>* explicit_kinds) {
  auto buf = buffer();
  if (!buf) {
    return false;
  }
  const Glib::ustring old =
      buf->get_iter_at_offset(start_off).get_text(buf->get_iter_at_offset(end_off));
  const int old_nl = static_cast<int>(count_newlines(old.data(), old.bytes()));
  const int new_nl = static_cast<int>(count_newlines(neu.data(), neu.bytes()));
  const bool keep = !source_lines_.empty() &&
                    (old_nl == new_nl ||
                     (explicit_kinds != nullptr && !explicit_kinds->empty()));
  std::vector<char> kinds;
  if (keep) {
    snapshot_endings();
    kinds = (explicit_kinds != nullptr && !explicit_kinds->empty())
                ? *explicit_kinds
                : ending_kinds();
  }
  // A large replace on the attached view makes the next paint shape
  // every line. Detach for the edit, then measure one screen on the way
  // back. The caret stays at the start of the replaced span so that
  // screen is the top of the edit, not the end of the file.
  const bool park =
      !view_parked_ &&
      ((end_off - start_off) > 4000 || neu.bytes() > 4000);
  if (park) {
    park_document_view();
  }
  buf->begin_user_action();
  const bool saved_restore = ending_restore_;
  if (keep) {
    ending_restore_ = true;
  }
  buf->erase(buf->get_iter_at_offset(start_off), buf->get_iter_at_offset(end_off));
  buf->insert(buf->get_iter_at_offset(start_off), neu);
  ending_restore_ = saved_restore;
  buf->end_user_action();
  if (park) {
    const int caret = std::min(start_off, buf->get_char_count());
    buf->place_cursor(buf->get_iter_at_offset(caret));
    unpark_document_view();
  }
  if (keep && static_cast<int>(kinds.size()) == buf->get_line_count()) {
    remember_source_lines({}, kinds);
    virtual_breaks_ = count_virtual_breaks_in_source_lines();
  } else if (!source_lines_.empty()) {
    source_lines_.clear();
    clear_ending_history();
  }
  clear_find_highlights();
  update_undo_redo_sensitivity();
  update_status();
  return true;
}

void MainWindow::on_find() {
  if (loading_ || find_scan_.active) {
    return;
  }
  // Capture selection before the dialog takes focus so Search Selection Only
  // still has the user range after Find reselection. Clear the pin when Find
  // opens with no selection so a stale range is not reused.
  {
    auto buf = buffer();
    Gtk::TextIter a, b;
    if (buf->get_selection_bounds(a, b) && a != b) {
      pin_selection_only_range();
    } else {
      clear_selection_only_range();
    }
  }
  clear_extend_anchor();

  FindReplaceDialog dlg(*this, find_opts_);
  dlg.signal_hide().connect([this]() { on_find_dialog_hidden(); });
  dlg.on_action = [this, &dlg](FindReplaceDialog::Action action,
                               const FindOptions& opts) -> bool {
    find_opts_ = opts;
    if (!opts.search_selection_only) {
      clear_selection_only_range();
    } else if (!sel_only_range_valid_) {
      pin_selection_only_range();
    }
    if (!opts.extend_selection) {
      clear_extend_anchor();
    }
    auto no_selection = [this, &dlg]() {
      Gtk::MessageDialog miss(dlg, "No text is selected.", false,
                              Gtk::MESSAGE_INFO, Gtk::BUTTONS_OK, true);
      miss.set_secondary_text(
          "Search Selection Only needs a selection.");
      run_window_modal(miss);
    };
    auto bounds_ok = [this, &opts]() {
      Gtk::TextIter begin, end;
      return get_search_bounds(opts, begin, end);
    };

    switch (action) {
      case FindReplaceDialog::Action::Find: {
        if (find_scan_.active) {
          cancel_find_scan();
        }
        if (!bounds_ok()) {
          no_selection();
          return false;
        }
        FindOptions o = opts;
        // find_match() pumps the main loop, so this window (and the dialog
        // parented to it) may be gone when it returns. Check the shared
        // flag before touching any member or the dialog.
        const auto alive = alive_;
        const FindMatchResult found = find_match(o, false);
        if (!*alive) {
          return false;
        }
        // Start at Top applies to this search only. The next Find in the
        // dialog continues from the cursor. F3 still forces the flag off.
        if (opts.start_at_top) {
          dlg.clear_start_at_top();
          find_opts_.start_at_top = false;
        }
        if (found == FindMatchResult::Aborted || !get_visible()) {
          // Stopped early (window closing, text edited mid-scan, newer
          // search). Not a miss, so no "Text not found." (M3, L5).
          return false;
        }
        if (found == FindMatchResult::NotFound) {
          Gtk::MessageDialog miss(dlg, "Text not found.", false,
                                  Gtk::MESSAGE_INFO, Gtk::BUTTONS_OK, true);
          miss.set_secondary_text(opts.search_for);
          run_window_modal(miss);
          return false;
        }
        return true;
      }
      case FindReplaceDialog::Action::FindAll: {
        if (!bounds_ok()) {
          no_selection();
          return false;
        }
        // One capped scan, a chunk per idle, so Cancel stays responsive.
        // The selected hit follows Search Backwards.
        start_find_all(opts, &dlg);
        return true;
      }
      case FindReplaceDialog::Action::Replace: {
        if (find_scan_.active) {
          cancel_find_scan();
        }
        if (!bounds_ok()) {
          no_selection();
          return false;
        }
        const auto alive = alive_;
        const ReplaceResult result = replace_current(opts);
        if (!*alive) {
          return false;
        }
        if (result == ReplaceResult::Blocked) {
          Gtk::MessageDialog miss(dlg, "Cannot replace this selection.", false,
                                  Gtk::MESSAGE_INFO, Gtk::BUTTONS_OK, true);
          miss.set_secondary_text(
              "The selection extends past the match, and that match could "
              "not be replaced.");
          run_window_modal(miss);
          return false;
        }
        if (result == ReplaceResult::Aborted) {
          return false;
        }
        if (result == ReplaceResult::NotFound) {
          if (!get_visible()) {
            return false;
          }
          Gtk::MessageDialog miss(dlg, "Text not found.", false,
                                  Gtk::MESSAGE_INFO, Gtk::BUTTONS_OK, true);
          miss.set_secondary_text(opts.search_for);
          run_window_modal(miss);
          return false;
        }
        return true;
      }
      case FindReplaceDialog::Action::ReplaceAll: {
        if (!bounds_ok()) {
          no_selection();
          return false;
        }
        // Whole-range replacement. Chunked so Cancel works, with a warning
        // when the grouped undo record would be huge.
        start_replace_all(opts, &dlg);
        return true;
      }
      default:
        return false;
    }
  };

  const auto alive = alive_;
  run_window_modal(dlg);
  if (!*alive) {
    return;
  }
  find_opts_ = dlg.options();
  // After first successful find, clear start_at_top for Find Next.
  find_opts_.start_at_top = false;
  // options() copies the checkbox, which would turn Extend back on after
  // the hide handler cleared it.
  find_opts_.extend_selection = false;
}

void MainWindow::on_find_next() {
  if (loading_ || find_scan_.active) {
    return;
  }
  if (find_opts_.search_for.empty()) {
    on_find();
    return;
  }
  FindOptions o = find_opts_;
  o.start_at_top = false;
  o.extend_selection = find_opts_.extend_selection;
  if (o.search_selection_only) {
    // Pin whatever is selected now. A range remembered from the last Find
    // dialog is not still on screen. The match Find just selected is not
    // a range either: searching only that span finds the same hit again.
    clear_selection_only_range();
    auto buf = buffer();
    Gtk::TextIter sel_a, sel_b;
    if (!buf || !buf->get_selection_bounds(sel_a, sel_b) || sel_a == sel_b) {
      last_notice_ = "No text is selected.";
      if (!test_mode()) {
        Gtk::MessageDialog miss(*this, "No text is selected.", false,
                                Gtk::MESSAGE_INFO, Gtk::BUTTONS_OK, true);
        miss.set_secondary_text("Search Selection Only needs a selection.");
        run_window_modal(miss);
      }
      return;
    }
    bool last_match_selected = false;
    if (last_match_valid_ && last_match_start_ && last_match_end_) {
      const auto match_start = buf->get_iter_at_mark(last_match_start_);
      const auto match_end = buf->get_iter_at_mark(last_match_end_);
      last_match_selected = sel_a.compare(match_start) == 0 &&
                            sel_b.compare(match_end) == 0;
    }
    if (last_match_selected) {
      o.search_selection_only = false;
    } else {
      pin_selection_only_range();
    }
  }
  // find_match() pumps the main loop; this window may be destroyed by the
  // time it returns, so check the shared flag before touching members.
  const auto alive = alive_;
  const FindMatchResult found = find_match(o, true);
  if (!*alive) {
    return;
  }
  if (found == FindMatchResult::Aborted || !get_visible()) {
    // Stopped early (window closing, text edited mid-scan, newer search).
    // Not a miss, so no "Text not found." (M3, L5).
    return;
  }
  if (found == FindMatchResult::NotFound) {
    last_notice_ = "Text not found.";
    if (test_mode()) {
      return;
    }
    Gtk::MessageDialog miss(*this, "Text not found.", false, Gtk::MESSAGE_INFO,
                            Gtk::BUTTONS_OK, true);
    miss.set_secondary_text(find_opts_.search_for);
    run_window_modal(miss);
  }
}

void MainWindow::on_go_to_line() {
  if (loading_ || find_scan_.active) {
    return;
  }
  Gtk::Dialog dlg("Go to Line", *this, true);
  dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dlg.add_button("_Go", Gtk::RESPONSE_OK);
  dlg.set_default_response(Gtk::RESPONSE_OK);

  auto* box = dlg.get_content_area();
  box->set_spacing(8);
  box->set_border_width(10);
  auto* label = Gtk::manage(new Gtk::Label("Line number:", true));
  label->set_halign(Gtk::ALIGN_START);
  auto* entry = Gtk::manage(new Gtk::Entry());
  entry->set_activates_default(true);
  auto buf = buffer();
  auto iter = buf->get_iter_at_mark(buf->get_insert());
  entry->set_text(
      std::to_string(logical_line_for_buffer_line(iter.get_line())));
  box->pack_start(*label, Gtk::PACK_SHRINK);
  box->pack_start(*entry, Gtk::PACK_SHRINK);
  dlg.show_all();

  const auto alive = alive_;
  if (run_window_modal(dlg) == Gtk::RESPONSE_OK) {
    if (!*alive) {
      return;
    }
    int line = 0;
    if (!parse_go_to_line(entry->get_text().raw(), line)) {
      Gtk::MessageDialog bad(dlg, "Invalid line number.", false,
                             Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
      run_window_modal(bad);
    } else {
      if (line < 1) {
        line = 1;
      }
      const int max_line = logical_line_count();
      if (line > max_line) {
        line = max_line;
      }
      auto dest = buf->get_iter_at_line(buffer_line_for_logical_line(line));
      buf->place_cursor(dest);
      text_view_.scroll_to(dest);
      update_status();
    }
  }
}

void MainWindow::on_toggle_wrap() {
  if (!wrap_item_) {
    return;
  }
  if (suppress_wrap_pref_) {
    text_view_.set_wrap_mode(wrap_item_->get_active() ? Gtk::WRAP_WORD_CHAR
                                                      : Gtk::WRAP_NONE);
    sync_long_line_window();
    return;
  }
  if (wrap_item_->get_active() && buffer_has_long_line()) {
    suppress_wrap_pref_ = true;
    wrap_item_->set_active(false);
    suppress_wrap_pref_ = false;
    text_view_.set_wrap_mode(Gtk::WRAP_NONE);
    sync_long_line_window();
    report_error(
        "Wrap stays off.",
        "A line is still too long to wrap. Wrap turns back on when that line is shorter.");
    return;
  }
  text_view_.set_wrap_mode(wrap_item_->get_active() ? Gtk::WRAP_WORD_CHAR
                                                    : Gtk::WRAP_NONE);
  app_.set_wrap_text(wrap_item_->get_active());
  sync_long_line_window();
  if (gutter_) {
    gutter_->queue_draw();
  }
}

void MainWindow::on_toggle_line_numbers() {
  if (!gutter_ || !line_numbers_item_) {
    return;
  }
  gutter_->set_visible_gutter(line_numbers_item_->get_active());
}

void MainWindow::apply_tab_width(int spaces) {
  tab_width_ = spaces;
  app_.set_tab_width(spaces);
  auto layout = text_view_.create_pango_layout(std::string(spaces, ' '));
  layout->set_font_description(font_desc_);
  int tw = 0, th = 0;
  layout->get_pixel_size(tw, th);
  Pango::TabArray tabs(1, true);
  tabs.set_tab(0, Pango::TAB_LEFT, tw);
  text_view_.set_tabs(tabs);
  text_view_.set_tab_width(static_cast<guint>(spaces));
  (void)th;
}

void MainWindow::on_tab_width() {
  if (loading_ || find_scan_.active) {
    return;
  }
  Gtk::Dialog dlg("Tab Width", *this, true);
  dlg.add_button("_Cancel", Gtk::RESPONSE_CANCEL);
  dlg.add_button("_OK", Gtk::RESPONSE_OK);
  dlg.set_default_response(Gtk::RESPONSE_OK);

  auto* box = dlg.get_content_area();
  box->set_spacing(6);
  box->set_border_width(10);
  auto* label = Gtk::manage(new Gtk::Label("Spaces per tab:"));
  label->set_halign(Gtk::ALIGN_START);
  box->pack_start(*label, Gtk::PACK_SHRINK);

  Gtk::RadioButton::Group group;
  auto* r2 = Gtk::manage(new Gtk::RadioButton(group, "2"));
  auto* r4 = Gtk::manage(new Gtk::RadioButton(group, "4"));
  auto* r8 = Gtk::manage(new Gtk::RadioButton(group, "8"));
  if (tab_width_ == 2) {
    r2->set_active(true);
  } else if (tab_width_ == 8) {
    r8->set_active(true);
  } else {
    r4->set_active(true);
  }
  box->pack_start(*r2, Gtk::PACK_SHRINK);
  box->pack_start(*r4, Gtk::PACK_SHRINK);
  box->pack_start(*r8, Gtk::PACK_SHRINK);
  dlg.show_all();

  const auto alive = alive_;
  if (run_window_modal(dlg) == Gtk::RESPONSE_OK && *alive) {
    int w = 4;
    if (r2->get_active()) {
      w = 2;
    } else if (r8->get_active()) {
      w = 8;
    }
    apply_tab_width(w);
  }
}

void MainWindow::install_editor_font(const Pango::FontDescription& desc) {
  if (!font_css_) {
    font_css_ = Gtk::CssProvider::create();
    text_view_.get_style_context()->add_provider(
        font_css_, GTK_STYLE_PROVIDER_PRIORITY_USER);
  }
  font_css_->load_from_data(editor_font_css(desc));

  auto buf = buffer();
  if (!buf) {
    return;
  }
  if (!font_tag_) {
    font_tag_ = buf->create_tag("lunduke-editor-font");
  }
  font_tag_->property_font_desc() = desc;
  apply_editor_font_tag();
}

void MainWindow::apply_editor_font_tag() {
  if (!font_tag_) {
    return;
  }
  auto buf = buffer();
  if (!buf || buf->begin() == buf->end()) {
    return;
  }
  const bool modified = buf->get_modified();
  buf->apply_tag(font_tag_, buf->begin(), buf->end());
  if (buf->get_modified() != modified) {
    buf->set_modified(modified);
  }
}

void MainWindow::on_font_tag_inserted(const Gtk::TextBuffer::iterator& pos,
                                     const Glib::ustring& text,
                                     int /*bytes*/) {
  // Runs after the default insert, so pos is the end of the new text.
  // Tag that range. A forward look tags the characters that were already
  // there when the insert repeats them (a duplicated first line, a
  // matching prefix, the same letters mid-line) and leaves the new
  // characters in the theme monospace.
  // Open and reload set the whole buffer after seeding_. Undo and redo
  // reinsert while ending_restore_ is set; those characters need the tag
  // too. GTK 3 tag-on toggles are right-gravity and there is no per-tag
  // gravity property, so an insert at offset 0 does not inherit the face
  // from the following text. This handler is what applies it.
  if (!font_tag_ || text.empty() || seeding_) {
    return;
  }
  auto buf = buffer();
  if (!buf) {
    return;
  }
  const bool modified = buf->get_modified();
  const int n = static_cast<int>(text.length());
  const int end_off = pos.get_offset();
  if (end_off >= n) {
    Gtk::TextIter start = pos;
    if (start.backward_chars(n)) {
      buf->apply_tag(font_tag_, start, pos);
    }
  }
  if (buf->get_modified() != modified) {
    buf->set_modified(modified);
  }
  sync_long_line_window();
}

void MainWindow::apply_font(const Pango::FontDescription& desc,
                            bool user_chosen) {
  font_desc_ = desc;
  font_user_chosen_ = user_chosen;
  app_.set_font(desc.to_string(), user_chosen);
  // The monospace style class forces the theme's monospace family. Use it
  // only when the user has not picked a face. The CSS provider and the
  // buffer tag carry the actual family and size. override_font does not
  // change GtkSourceView's layout on GTK 3.24.
  text_view_.set_monospace(!user_chosen);
  install_editor_font(desc);
  apply_tab_width(tab_width_);
  if (gutter_) {
    gutter_->refresh();
  }
}

void MainWindow::on_font() {
  if (loading_ || find_scan_.active) {
    return;
  }
  Gtk::FontChooserDialog dlg("Font", *this);
  dlg.set_font_desc(font_desc_);
  const auto alive = alive_;
  if (run_window_modal(dlg) == Gtk::RESPONSE_OK && *alive) {
    apply_font(dlg.get_font_desc(), true);
  }
}


void MainWindow::on_page_setup() {
  if (loading_ || find_scan_.active) {
    return;
  }
  if (!print_settings_) {
    print_settings_ = Gtk::PrintSettings::create();
  }
  if (!page_setup_) {
    page_setup_ = Gtk::PageSetup::create();
  }
  const auto alive = alive_;
  auto& app = app_;
  ++modal_depth_;
  app.push_reentry();
  auto updated =
      Gtk::run_page_setup_dialog(*this, page_setup_, print_settings_);
  if (*alive && modal_depth_ > 0) {
    --modal_depth_;
  }
  app.pop_reentry();
  if (*alive) {
    page_setup_ = updated;
  }
}

int MainWindow::measure_print_tab(
    const Glib::RefPtr<Gtk::PrintContext>& context) const {
  auto layout = context->create_pango_layout();
  layout->set_font_description(font_desc_);
  const int spaces = std::max(1, tab_width_);
  layout->set_text(Glib::ustring(spaces, ' '));
  int width = 0;
  int height = 0;
  layout->get_size(width, height);
  (void)height;
  if (width < 1) {
    width = spaces * Pango::SCALE;
  }
  return width;
}

void MainWindow::configure_print_layout(
    const Glib::RefPtr<Pango::Layout>& layout,
    const Glib::RefPtr<Gtk::PrintContext>& context, int width_pango) {
  layout->set_font_description(font_desc_);
  layout->set_width(width_pango);
  layout->set_wrap(Pango::WRAP_WORD_CHAR);
  // Tab stops come from the print context, in pango units. The on-screen
  // tab array is in pixels and is the wrong width once the DPI changes.
  const int tab = measure_print_tab(context);
  Pango::TabArray tabs(1, false);
  tabs.set_tab(0, Pango::TAB_LEFT, tab);
  layout->set_tabs(tabs);
  last_print_tab_pos_ = tab;
  print_tabs_in_pixels_ = false;
}

int MainWindow::next_print_end(int offset) {
  auto buf = buffer();
  if (!buf) {
    return offset;
  }
  const int total = buf->get_char_count();
  if (offset >= total) {
    return total;
  }
  const bool vbreaks = has_virtual_breaks(buf);
  int pos = offset;
  while (pos < total) {
    auto iter = buf->get_iter_at_offset(pos);
    const int line_idx = iter.get_line();
    auto line_end = iter;
    if (!line_end.ends_line()) {
      line_end.forward_to_line_end();
    }
    int end = line_end.get_offset();
    bool stepped_nl = false;
    if (end < total) {
      auto nl = buf->get_iter_at_offset(end);
      const gunichar ch = nl.get_char();
      if (ch == '\n' || ch == '\r') {
        ++end;
        stepped_nl = true;
      }
    }
    if (end <= pos) {
      end = std::min(total, pos + 1);
    }
    pos = end;
    const bool is_virtual =
        vbreaks && stepped_nl && line_idx >= 0 &&
        static_cast<std::size_t>(line_idx) < source_lines_.size() &&
        source_lines_[static_cast<std::size_t>(line_idx)].kind == 'v';
    if (!is_virtual) {
      break;
    }
  }
  return pos;
}

double MainWindow::measure_print_chunk(
    const Glib::RefPtr<Gtk::PrintContext>& context, int width_pango, int start,
    int end, double min_height) {
  auto buf = buffer();
  if (!buf || end <= start) {
    return min_height;
  }
  const Glib::ustring text(extract_logical_range(
      buf, buf->get_iter_at_offset(start), buf->get_iter_at_offset(end)));
  auto layout = context->create_pango_layout();
  configure_print_layout(layout, context, width_pango);
  layout->set_text(text);
  double height = 0.0;
  const int n_lines = layout->get_line_count();
  for (int i = 0; i < n_lines; ++i) {
    auto line = layout->get_line(i);
    Pango::Rectangle ink, logical;
    line->get_extents(ink, logical);
    height += static_cast<double>(logical.get_height()) / Pango::SCALE;
  }
  if (height < 1.0) {
    return min_height;
  }
  return height;
}

void MainWindow::draw_print_layout(const Cairo::RefPtr<Cairo::Context>& cr,
                                   const Glib::RefPtr<Pango::Layout>& layout,
                                   double& y, int row_begin, int row_end) const {
  if (!layout) {
    return;
  }
  // y is the top of the next line box. show_in_cairo_context draws on the
  // baseline; logical.y is that baseline relative to the top (usually
  // negative). Starting at y=0 clips the ascent on every page.
  // A long line keeps one layout and is drawn a visual-row slice at a time
  // so tab stops and wrapping do not restart at a character cut.
  const int n_lines = layout->get_line_count();
  if (row_begin < 0) {
    row_begin = 0;
  }
  if (row_end > n_lines) {
    row_end = n_lines;
  }
  for (int i = row_begin; i < row_end; ++i) {
    auto line = layout->get_line(i);
    Pango::Rectangle ink, logical;
    line->get_extents(ink, logical);
    const double line_height =
        static_cast<double>(logical.get_height()) / Pango::SCALE;
    const double baseline =
        y - static_cast<double>(logical.get_y()) / Pango::SCALE;
    cr->move_to(static_cast<double>(logical.get_x()) / Pango::SCALE, baseline);
    line->show_in_cairo_context(cr);
    y += line_height > 0.0 ? line_height : 1.0;
  }
}

void MainWindow::on_begin_print(
    const Glib::RefPtr<Gtk::PrintContext>& context) {
  print_page_breaks_.clear();
  print_pages_.clear();
  auto buf = buffer();
  if (!buf || !context) {
    return;
  }
  const int total = buf->get_char_count();
  const double page_height = std::max(1.0, context->get_height());
  const double page_width = std::max(1.0, context->get_width());
  const int width =
      static_cast<int>(std::floor(page_width * Pango::SCALE));

  double line_height = 12.0;
  {
    auto sample = context->create_pango_layout();
    configure_print_layout(sample, context, width);
    sample->set_text("Ag");
    Pango::Rectangle ink, logical;
    sample->get_extents(ink, logical);
    const double h = static_cast<double>(logical.get_height()) / Pango::SCALE;
    if (h > 1.0) {
      line_height = h;
    }
  }

  PrintPage page;
  Glib::ustring pending;
  // Height of slices already placed on this page. A tab or a wrapped line
  // flushes earlier lines into those slices. The next short lines have to
  // add their own height to this, or the page looks empty and keeps
  // accepting lines that then draw past the bottom.
  double committed = 0.0;
  double used = 0.0;
  bool page_empty = true;

  auto layout_rows_height = [&](const Glib::RefPtr<Pango::Layout>& layout,
                                int row_begin, int row_end) -> double {
    if (!layout) {
      return 0.0;
    }
    double height = 0.0;
    const int n = layout->get_line_count();
    if (row_begin < 0) {
      row_begin = 0;
    }
    if (row_end > n) {
      row_end = n;
    }
    for (int i = row_begin; i < row_end; ++i) {
      auto line = layout->get_line(i);
      if (!line) {
        continue;
      }
      Pango::Rectangle line_ink;
      Pango::Rectangle line_logical;
      line->get_extents(line_ink, line_logical);
      const double h =
          static_cast<double>(line_logical.get_height()) / Pango::SCALE;
      // A blank line can report a zero box. Count the font's line height
      // so a run of blank lines still fills the page.
      height += h > 0.0 ? h : line_height;
    }
    return height;
  };

  auto flush_pending = [&]() {
    if (pending.empty()) {
      return;
    }
    auto layout = context->create_pango_layout();
    configure_print_layout(layout, context, width);
    layout->set_text(pending);
    PrintSlice slice;
    slice.layout = layout;
    slice.row_begin = 0;
    slice.row_end = std::max(1, layout->get_line_count());
    committed += layout_rows_height(layout, slice.row_begin, slice.row_end);
    page.slices.push_back(std::move(slice));
    pending.clear();
    used = committed;
  };

  // Sum of the line boxes in one layout. That is what draw adds up.
  // A row measured on its own is a little shorter, and a page of those
  // rows runs past the bottom.
  auto block_height = [&](const Glib::ustring& block) -> double {
    if (block.empty()) {
      return 0.0;
    }
    auto layout = context->create_pango_layout();
    configure_print_layout(layout, context, width);
    layout->set_text(block);
    return layout_rows_height(layout, 0, layout->get_line_count());
  };

  // push the page that just filled. The break is where the next page starts.
  auto close_page = [&](int break_at) {
    flush_pending();
    if (page.slices.empty()) {
      used = 0.0;
      committed = 0.0;
      page_empty = true;
      return;
    }
    print_pages_.push_back(std::move(page));
    page = PrintPage{};
    print_page_breaks_.push_back(break_at);
    used = 0.0;
    committed = 0.0;
    page_empty = true;
  };

  int offset = 0;
  while (offset < total) {
    const int chunk_end = next_print_end(offset);
    if (chunk_end <= offset) {
      break;
    }
    const Glib::ustring text(extract_logical_range(
        buf, buf->get_iter_at_offset(offset),
        buf->get_iter_at_offset(chunk_end)));
    const int chars = static_cast<int>(text.length());
    const bool has_tab = text.find('\t') != Glib::ustring::npos;
    // Measure the line with the print layout. A space-width guess calls a
    // run of W or fullwidth glyphs "simple" and reserves one row, then the
    // wrapped rows paint off the bottom of the page.
    int visual_rows = 1;
    double row_height = line_height;
    if (!has_tab && chars < kLongLineChars) {
      Glib::ustring probe = text;
      if (!probe.empty() && probe[probe.length() - 1] == '\n') {
        probe.erase(probe.length() - 1, 1);
      }
      if (!probe.empty() && probe[probe.length() - 1] == '\r') {
        probe.erase(probe.length() - 1, 1);
      }
      auto measured = context->create_pango_layout();
      configure_print_layout(measured, context, width);
      measured->set_text(probe);
      visual_rows = std::max(1, measured->get_line_count());
      if (visual_rows == 1) {
        Pango::Rectangle ink, logical;
        measured->get_extents(ink, logical);
        const double h =
            static_cast<double>(logical.get_height()) / Pango::SCALE;
        if (h > 0.0) {
          row_height = h;
        }
      }
    }
    const bool complex = has_tab || chars >= kLongLineChars || visual_rows > 1;

    if (!complex) {
      // Leave a few points, then compare the combined layout before the
      // page is closed. The per-line probe above still rejects a wrapped
      // run of wide glyphs. `committed` is the height already placed
      // (tabs, wraps, earlier blocks). The new block is added to that,
      // and the page closes before the sum passes the bottom.
      const double kPrintSlack = 4.0;
      const bool near_end =
          !page_empty && (used + row_height + kPrintSlack > page_height ||
                          used > page_height * 0.85);
      if (near_end) {
        const double total = committed + block_height(pending + text);
        if (total > page_height) {
          close_page(offset);
          pending.append(text);
          used = row_height;
        } else {
          pending.append(text);
          used = total;
        }
      } else {
        if (!page_empty && used + row_height > page_height) {
          close_page(offset);
        }
        pending.append(text);
        used += row_height;
      }
      page_empty = false;
      offset = chunk_end;
      continue;
    }

    flush_pending();
    auto layout = context->create_pango_layout();
    configure_print_layout(layout, context, width);
    layout->set_text(text);
    const int rows = std::max(1, layout->get_line_count());
    std::vector<double> heights(static_cast<std::size_t>(rows), line_height);
    for (int i = 0; i < rows; ++i) {
      auto line = layout->get_line(i);
      Pango::Rectangle ink, logical;
      line->get_extents(ink, logical);
      const double h =
          static_cast<double>(logical.get_height()) / Pango::SCALE;
      heights[static_cast<std::size_t>(i)] = h > 0.0 ? h : line_height;
    }

    int row = 0;
    while (row < rows) {
      if (!page_empty &&
          used + heights[static_cast<std::size_t>(row)] > page_height) {
        close_page(offset);
      }
      int row_end = row;
      double slice_h = 0.0;
      while (row_end < rows) {
        const double h = heights[static_cast<std::size_t>(row_end)];
        if (row_end > row &&
            ((page_empty && slice_h + h > page_height) ||
             (!page_empty && used + slice_h + h > page_height))) {
          break;
        }
        slice_h += h;
        ++row_end;
        if (page_empty && slice_h >= page_height) {
          break;
        }
      }
      if (row_end == row) {
        slice_h = heights[static_cast<std::size_t>(row)];
        row_end = row + 1;
      }
      PrintSlice slice;
      slice.layout = layout;
      slice.row_begin = row;
      slice.row_end = row_end;
      const double placed =
          layout_rows_height(layout, slice.row_begin, slice.row_end);
      page.slices.push_back(std::move(slice));
      committed += placed;
      used += placed;
      page_empty = false;
      row = row_end;
    }
    offset = chunk_end;
  }

  flush_pending();
  if (!page.slices.empty()) {
    print_pages_.push_back(std::move(page));
  }
  if (print_pages_.empty()) {
    print_pages_.push_back(PrintPage{});
  }
  // The last page has no following break.
  if (!print_page_breaks_.empty() &&
      print_page_breaks_.size() >= print_pages_.size()) {
    print_page_breaks_.resize(print_pages_.size() - 1);
  }
}

void MainWindow::on_draw_page(const Glib::RefPtr<Gtk::PrintContext>& context,
                              int page_nr) {
  if (!context || page_nr < 0 ||
      static_cast<std::size_t>(page_nr) >= print_pages_.size()) {
    return;
  }
  auto cr = context->get_cairo_context();
  cr->set_source_rgb(0.0, 0.0, 0.0);
  double y = 0.0;
  for (const auto& slice : print_pages_[static_cast<std::size_t>(page_nr)].slices) {
    draw_print_layout(cr, slice.layout, y, slice.row_begin, slice.row_end);
  }
}

void MainWindow::on_print() {
  if (loading_ || find_scan_.active) {
    return;
  }
  if (!print_settings_) {
    print_settings_ = Gtk::PrintSettings::create();
  }
  if (!page_setup_) {
    page_setup_ = Gtk::PageSetup::create();
  }

  auto op = Gtk::PrintOperation::create();
  op->set_print_settings(print_settings_);
  op->set_default_page_setup(page_setup_);
  op->set_embed_page_setup(true);
  op->set_unit(Gtk::UNIT_POINTS);
  op->set_job_name(current_basename());
  op->set_allow_async(false);

  const auto alive = alive_;
  auto& app = app_;
  Gtk::PrintOperation* raw_op = op.operator->();
  sigc::connection begin_conn = op->signal_begin_print().connect(
      [this, alive, raw_op](const Glib::RefPtr<Gtk::PrintContext>& context) {
        if (!*alive) {
          return;
        }
        on_begin_print(context);
        const int n_pages = static_cast<int>(print_page_breaks_.size()) + 1;
        raw_op->set_n_pages(std::max(1, n_pages));
      });
  sigc::connection draw_conn = op->signal_draw_page().connect(
      [this, alive](const Glib::RefPtr<Gtk::PrintContext>& context,
                    int page_nr) {
        if (!*alive) {
          return;
        }
        on_draw_page(context, page_nr);
      });

  try {
    ++modal_depth_;
    app.push_reentry();
    const auto result =
        op->run(Gtk::PRINT_OPERATION_ACTION_PRINT_DIALOG, *this);
    if (*alive && modal_depth_ > 0) {
      --modal_depth_;
    }
    app.pop_reentry();
    if (!*alive) {
      begin_conn.disconnect();
      draw_conn.disconnect();
      return;
    }
    if (result == Gtk::PRINT_OPERATION_RESULT_APPLY) {
      print_settings_ = op->get_print_settings();
    }
  } catch (const Gtk::PrintError& error) {
    if (*alive && modal_depth_ > 0) {
      --modal_depth_;
    }
    app.pop_reentry();
    if (!*alive) {
      begin_conn.disconnect();
      draw_conn.disconnect();
      return;
    }
    Gtk::MessageDialog err(*this, "Could not print.", false,
                           Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
    err.set_secondary_text(error.what());
    run_window_modal(err);
    if (!*alive) {
      begin_conn.disconnect();
      draw_conn.disconnect();
      return;
    }
  }

  begin_conn.disconnect();
  draw_conn.disconnect();
  print_page_breaks_.clear();
  print_pages_.clear();
}

void MainWindow::on_about() {
  Gtk::AboutDialog dlg;
  dlg.set_transient_for(*this);
  dlg.set_program_name("Lunduke Edit");
  dlg.set_version(kVersion);
  dlg.set_copyright("© 2026 The Lunduke Journal");
  dlg.set_website("https://lunduke.com");
  dlg.set_website_label("lunduke.com");
  dlg.set_license_type(Gtk::LICENSE_GPL_3_0);
  dlg.set_comments(
      "A light text editor for the Lunduke Computer Operating System.");
  dlg.set_logo_icon_name(resolve_app_icon_name());
  std::vector<Glib::ustring> authors{"The Lunduke Journal"};
  dlg.set_authors(authors);
  run_window_modal(dlg);
}

}  // namespace lundukeedit
