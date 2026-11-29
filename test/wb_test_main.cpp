#include "wb_test.hpp"

#include <clocale>
#include <cstdlib>
#include <string_view>

/* Shared entry point for the unit-test executables: run every registered case
 * and report. Exit status is the number of failed checks (clamped), so a
 * non-zero code fails `meson test`. */
int main() {
	/* Run under a locale of the build's choosing (a comma-decimal one, for
	 * the tests run twice: numbers must read and write the same in it). */
	if (const char *locale = std::getenv("WB_TEST_LOCALE")) {
		if (std::setlocale(LC_ALL, locale) == nullptr) {
			std::fprintf(stderr, "WB_TEST_LOCALE=%s isn't available: skipped\n", locale);
			return 77;
		}
		/* (one that loads but doesn't write decimals with a comma here, a
		 * partial build of it: these runs would prove nothing) */
		char probe[16];
		std::snprintf(probe, sizeof probe, "%.1f", 1.5);
		if (std::string_view(probe) != "1,5") {
			std::fprintf(stderr, "WB_TEST_LOCALE=%s writes 1.5 as %s here: skipped\n", locale, probe);
			return 77;
		}
	}
	for (const ::wb::test::Case &test_case : ::wb::test::registry()) {
		std::printf("[ RUN  ] %.*s\n", static_cast<int>(test_case.name.size()),
				test_case.name.data());
		test_case.fn();
	}

	int failures = ::wb::test::failure_count();
	if (failures != 0) {
		std::fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	std::printf("all checks passed\n");
	return 0;
}
