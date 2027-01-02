#include "llvmvm/core/util.h"
#include "tests/common/test_harness.h"

namespace {

using llvmvm::util::deriveTestFileStem;
using llvmvm::util::globMatchPathOrBase;
using llvmvm::util::GtestFilterPathMatcher;
using llvmvm::util::isTestRegistrationPath;

LLVMVM_TEST(GtestFilterMatcher, TestRegistrationPathAndStem) {
  ASSERT_TRUE(isTestRegistrationPath("obj/foo/alpha_unittest.o"));
  ASSERT_TRUE(isTestRegistrationPath("obj/foo/beta_browsertest.o"));
  ASSERT_TRUE(isTestRegistrationPath("obj/foo/gamma_test.o"));
  ASSERT_TRUE(isTestRegistrationPath("obj/foo/delta_tests.o"));
  ASSERT_TRUE(isTestRegistrationPath("obj/foo/sample_datatest.o"));
  ASSERT_FALSE(isTestRegistrationPath("obj/foo/prod.o"));
  ASSERT_FALSE(isTestRegistrationPath("obj/foo/harness.o"));
  ASSERT_FALSE(isTestRegistrationPath("obj/foo/gtest-death-test.o"));
  ASSERT_FALSE(isTestRegistrationPath("obj/foo/init_fuzztest.o"));

  ASSERT_TRUE(deriveTestFileStem("obj/a/sample_widget_util_unittest.o") == "samplewidgetutil");
  // Stems shorter than 8 characters are rejected to avoid overly broad prefix collisions.
  ASSERT_TRUE(deriveTestFileStem("obj/a/sample_datatest.o").empty());
  ASSERT_TRUE(deriveTestFileStem("obj/a/alpha_unittest.o").empty());
}

LLVMVM_TEST(GtestFilterMatcher, PositiveAndNegativeFilters) {
  auto m_alpha = GtestFilterPathMatcher::compile("AlphaTest.*");
  ASSERT_TRUE(!m_alpha.empty());
  ASSERT_TRUE(m_alpha.matches("obj/foo/alpha_unittest.o"));
  ASSERT_FALSE(m_alpha.matches("obj/foo/beta_browsertest.o"));
  ASSERT_FALSE(m_alpha.matches("obj/foo/gamma_test.o"));

  // Colon-separated positive patterns.
  auto m_multi = GtestFilterPathMatcher::compile("AlphaTest.*:GammaTest.Run");
  ASSERT_TRUE(m_multi.matches("obj/foo/alpha_unittest.o"));
  ASSERT_TRUE(m_multi.matches("obj/foo/gamma_test.o"));
  ASSERT_FALSE(m_multi.matches("obj/foo/beta_browsertest.o"));

  // Whole-suite negative exclusion drops the file.
  auto m_neg_suite = GtestFilterPathMatcher::compile("AlphaTest.*:BetaTest.*-BetaTest.*");
  ASSERT_TRUE(m_neg_suite.matches("obj/foo/alpha_unittest.o"));
  ASSERT_FALSE(m_neg_suite.matches("obj/foo/beta_browsertest.o"));

  // Specific test-case negative exclusion keeps the owning test file hot.
  auto m_neg_case = GtestFilterPathMatcher::compile("AlphaTest.*-AlphaTest.Disabled");
  ASSERT_TRUE(m_neg_case.matches("obj/foo/alpha_unittest.o"));

  // Mixed specific test-case + whole-suite negative exclusions.
  auto m_neg_mixed =
      GtestFilterPathMatcher::compile("AlphaTest.*:BetaTest.*-AlphaTest.Disabled:BetaTest.*");
  ASSERT_TRUE(m_neg_mixed.matches("obj/foo/alpha_unittest.o"));
  ASSERT_FALSE(m_neg_mixed.matches("obj/foo/beta_browsertest.o"));

  // Catch-all positive with whole-suite negative exclusion.
  auto m_star_neg = GtestFilterPathMatcher::compile("*-BetaTest.*");
  ASSERT_TRUE(m_star_neg.matches("obj/foo/alpha_unittest.o"));
  ASSERT_FALSE(m_star_neg.matches("obj/foo/beta_browsertest.o"));

  auto m_leading_neg = GtestFilterPathMatcher::compile("-BetaTest.*");
  ASSERT_TRUE(m_leading_neg.matches("obj/foo/alpha_unittest.o"));
  ASSERT_FALSE(m_leading_neg.matches("obj/foo/beta_browsertest.o"));

  // Catch-all negative excludes everything.
  auto m_exclude_all = GtestFilterPathMatcher::compile("AlphaTest.*-*.*");
  ASSERT_FALSE(m_exclude_all.matches("obj/foo/alpha_unittest.o"));

  // Empty filter stays empty.
  ASSERT_TRUE(GtestFilterPathMatcher::compile("").empty());
  ASSERT_TRUE(GtestFilterPathMatcher::compile("   ").empty());
}

LLVMVM_TEST(GtestFilterMatcher, AnonymousFixtureBoundaryPrefixMatch) {
  auto m_prefix = GtestFilterPathMatcher::compile("SampleWidgetUtilLoadTest.*");
  ASSERT_TRUE(m_prefix.matches("obj/a/sample_widget_util_unittest.o"));

  auto m_midword = GtestFilterPathMatcher::compile("SampleWidgetUtilityTest.*");
  ASSERT_FALSE(m_midword.matches("obj/a/sample_widget_util_unittest.o"));

  // Short stem "sample" must not match unrelated "SampleWidgetUtilLoadTest".
  ASSERT_FALSE(m_prefix.matches("obj/a/sample_datatest.o"));
}

LLVMVM_TEST(GtestFilterMatcher, GlobMatchPathOrBase) {
  ASSERT_TRUE(globMatchPathOrBase("*/test_support*/*",
                                  "obj/chrome/test/test_support_ui/in_process_browser_test.o"));
  ASSERT_TRUE(globMatchPathOrBase("in_process_browser_test.o",
                                  "obj/chrome/test/test_support_ui/in_process_browser_test.o"));
  ASSERT_TRUE(globMatchPathOrBase("alpha_?nittest.o", "obj/foo/alpha_unittest.o"));
  ASSERT_FALSE(globMatchPathOrBase("*/test_support*/*",
                                   "obj/chrome/test/browser_tests/pdf_extension_test.o"));
  ASSERT_FALSE(globMatchPathOrBase("", "obj/foo/prod.o"));
}

}  // namespace

LLVMVM_TEST_MAIN()
