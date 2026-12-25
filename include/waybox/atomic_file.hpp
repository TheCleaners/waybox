#ifndef WB_ATOMIC_FILE_HPP
#define WB_ATOMIC_FILE_HPP

#include <optional>
#include <sys/types.h>
#include <string>

namespace wb {

/*
 * `text` written to `path` whole or not at all: into a temporary file
 * beside it, made new (a unique name, created exclusively: an entry
 * already there, a symlink to another file say, is never written through
 * or shared with another save), written in full and synced, its mode set
 * through it (the file's own, if there was one; else the usual for a new
 * file, 0666 less the umask), then renamed over `path`. On failure only
 * that temporary file is removed, `path` left as it was, and `*error` says
 * why. False on failure.
 */
bool write_file_atomic(const std::string &path, const std::string &text, std::string *error,
		std::optional<mode_t> mode = std::nullopt);

/* Where `path` leads, links followed one by one: to the file, or to where
 * a dangling link says one would be. A loop: `path` itself. */
std::string resolve_links(const std::string &path);

/* Where a save of `path` goes, a link kept a link: the file it leads to,
 * there or (dotfiles not checked out yet) still to be made in a folder
 * that is. nullopt, and why (without the path), if it leads nowhere. */
std::optional<std::string> save_target(const std::string &path, std::string *why);

/* A file about to be changed: what it says now, and where to write it. */
struct FileToEdit {
	std::string target;          /* save_target()'s: write_file_atomic() there */
	std::string text;            /* "" if there's none */
	std::optional<mode_t> mode;  /* the file's own; nullopt: there's none */
};

/* `path` to be read, changed and written back. Only a missing file starts
 * empty: one that's there but can't be read (not allowed, not a regular
 * file, over `max_bytes`) or a link that leads nowhere gives nullopt, and
 * why ("PATH: ..."), so that nothing in it is lost. */
std::optional<FileToEdit> file_to_edit(const std::string &path, size_t max_bytes,
		std::string *why);

/* A regular file's contents, at most `max_bytes` (a longer one isn't
 * read at all); nullopt for anything else (missing, a FIFO or device,
 * which is opened without blocking and refused, one that fails halfway). For files a client's
 * choice of name picks, read on the compositor's thread. */
std::optional<std::string> read_regular_file(const std::string &path, size_t max_bytes);

}  // namespace wb

#endif /* WB_ATOMIC_FILE_HPP */
