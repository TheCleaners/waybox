#pragma once

/* A visitor built from lambdas, one per alternative of a variant:
 *
 *   std::visit(wb::overloaded{
 *       [](const reload::Command &c) { run(c.argv); },
 *       [](const reload::Signal &s) { send(s.name); },
 *       [](const auto &) {},  // the rest, if any are left on purpose
 *   }, in.reload);
 *
 * Without a catch-all, an alternative with no lambda doesn't compile. */

namespace wb {

template <class... F>
struct overloaded : F... {
	using F::operator()...;
};
template <class... F>
overloaded(F...) -> overloaded<F...>;

}  // namespace wb
