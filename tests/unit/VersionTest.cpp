#include "basic/Version.h"

#include <gtest/gtest.h>

TEST(Version, BannerMentionsCompilerAndLLVM) {
    std::string banner = alder::versionBanner();
    EXPECT_NE(banner.find("alderc " + alder::compilerVersion()), std::string::npos);
    EXPECT_NE(banner.find("LLVM 23."), std::string::npos);
}
