# Contributing to Waybox

Contributing just involves sending a pull request. You will probably be more
successful with your contribution if you visit
[#waybox](https://libera.chat/guides/connect) on
Libera.Chat, or opening an issue, upfront and discuss your plans.

Note: rules are made to be broken. Adjust or ignore any/all of these as you see
fit, but be prepared to justify it to your peers.

This was amended from [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots)
for the most part.

## Pull Requests

If you already have your own pull request habits, feel free to use them. If you
don't, however, allow me to make a suggestion: feature branches pulled from
upstream. Try this:

1. Fork Waybox
2. `git clone https://github.com/username/waybox && cd waybox`
3. `git remote add upstream https://github.com/TheCleaners/waybox`

You only need to do this once. You're never going to use your fork's master
branch. Instead, when you start working on a feature, do this:

1. `git fetch upstream`
2. `git checkout -b add-so-and-so-feature upstream/master`
3. Add and commit your changes
4. `git push -u origin add-so-and-so-feature`
5. Make a pull request from your feature branch

When you submit your pull request, your commit log should do most of the talking
when it comes to describing your changes and their motivation. In addition to
this, your pull request's comments will ideally include a test plan that the
reviewers can use to (1) demonstrate the problem on master, if applicable and
(2) verify that the problem no longer exists with your changes applied (or that
your new features work correctly). Document all of the edge cases you're aware
of so we can adequately test them - then verify the test plan yourself before
submitting.

## Openbox's Code and Waybox's License

Waybox is MIT-licensed; Openbox is GPL-2.0. Openbox is the reference for how
things should *behave*: its documentation and its source show which actions
exist, what their options mean, and what rc.xml and menu.xml accept. Read
it for that, then write Waybox's code in your own words and structure.

Don't copy Openbox's code, translations (`po/`), themes or the text of its
default rc.xml and menu.xml into Waybox, even adapted: GPL-2.0 material in
an MIT project would make the whole of it GPL. Matching Openbox's action
names, option names, file formats and default key bindings is fine; that's
the compatibility Waybox is for.

## Commit Messages

Please strive to write good commit messages. Here's some guidelines to follow:

The first line should be limited to 50 characters and should be a sentence that
completes the thought [When applied, this commit will...] *"Implement
cmd_move"* or *"Fix #742"* or *"Improve performance of arrange_windows on ARM"*
or similar.

The subsequent lines should be separated from the subject line by a single
blank line, and include optional details. In this you can give justification
for the change, [reference Github
issues](https://help.github.com/articles/closing-issues-via-commit-messages/),
or explain some of the subtler details of your patch. This is important because
when someone finds a line of code they don't understand later, they can use the
`git blame` command to find out what the author was thinking when they wrote
it. It's also easier to review your pull requests if they're separated into
logical commits that have good commit messages and justify themselves in the
extended commit description.

As a good rule of thumb, anything you might put into the pull request
description on Github is probably fair game for going into the extended commit
message as well.

See [here](https://chris.beams.io/posts/git-commit/) for more details.

## Code Review

When your changes are submitted for review, one or more core committers will
look over them. Smaller changes might be merged with little fanfare, but larger
changes will typically see review from several people. Be prepared to receive
some feedback - you may be asked to make changes to your work. Our code review
process is:

1. **Triage** the pull request. Do the commit messages make sense? Is a test
   plan necessary and/or present? Add anyone as reviewers that you think should
   be there (using the relevant GitHub feature, if you have the permissions, or
   with an @mention if necessary).
2. **Review** the code. Look for code style violations, naming convention
   violations, buffer overflows, memory leaks, logic errors, non-portable code
   (including GNU-isms), etc. For significant changes to the public API, loop in
   a couple more people for discussion.
3. **Execute** the test plan, if present.
4. **Merge** the pull request when all reviewers approve.
5. **File** follow-up tickets if appropriate.

## Style Reference

Waybox is written in C++20, on top of C libraries (wlroots, libwayland,
libxml2, GTK). The compositor is in `waybox/`, its settings program in
`wbconf/`, the agent tools in `agent/`, shared headers in `include/waybox/`
and the tests in `test/`.

Keep to standard C++20 and POSIX. Waybox builds with GCC and Clang, on Linux
and FreeBSD, with warnings as errors: code for one system says so as
`include/waybox/platform.hpp` describes.

### Brackets

Brackets go on the same line, including in functions. A single statement
after if/while/for needs none.
```cpp
void function() {
	if (condition1)
		do_thing1();

	if (condition2) {
		do_thing2();
		do_thing3();
	} else {
		do_thing4();
	}
}
```

### Indentation

Indentations are a single tab.

A long line that needs to be broken continues with two additional tabs, so
that the continuation can't be misread as part of the block it opens.
```cpp
if (condition1 && condition2 &&
		condition3 && condition4) {
	do_thing();
}
```

Try to break the line in the place which you think is the most appropriate.

### Line Length

Try to keep your lines under 100 columns, but you can break this rule if it
improves readability. Don't break lines indiscriminately, try to find nice
breaking points so your code is easy to read.

### Names

Functions, variables and members are `snake_case`, classes and enumerators
`CamelCase`. New code goes in a namespace: `wb`, or `wbconf` in `wbconf/`. The
compositor's older types and functions have a `wb_` prefix instead (`struct
wb_output`). What only one file uses goes in an anonymous namespace or is
`static`.

For include guards, use the header's filename relative to include. Uppercase
all of the characters, and replace any invalid characters with an underscore.

### Ownership

What a constructor takes, its destructor gives back; no cleanup by hand.
Use `std::unique_ptr` and the standard containers, and the wrappers there are
for C's objects:

* `wb::Listener` (`listener.hpp`) for a `wl_listener`: it disconnects itself.
* `wb::xml::Doc` and the others in `xml_ptr.hpp` for libxml2's, `glib_ptr.hpp`
  for GLib's, `wb::UniqueFd` (`unique_fd.hpp`) for a file descriptor.

Objects whose lives wlroots decides (a window, an output) are deleted in the
handler of their `destroy` signal.

### Errors

A function that can fail returns a `bool`, a `std::optional` or an empty
pointer, and says why in the log or in an argument for it.

### Tests

Logic that needs no compositor goes in a file of its own, with a unit test
(`test/NAME_test.cpp`, `wb_test.hpp`). Behavior is tested with Waybox running
headless (`test/integration/NAME_test.py`). Both are listed in
`test/meson.build`, and run with `meson test -C build`; `--suite unit` runs
only the first. Debug builds have AddressSanitizer and
UndefinedBehaviorSanitizer on.

### Text

What the user reads is in `_()`, whole sentences with `%s` where names go, so
that it can be translated; a source with its first one is added to
`po/POTFILES.in`. A new setting is described in `doc/waybox.5.scd`. Tests check
both. Spelling is American.
