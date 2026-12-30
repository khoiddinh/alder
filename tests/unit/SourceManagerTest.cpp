#include "basic/SourceManager.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>

using alder::FileID;
using alder::LineColumn;
using alder::SourceManager;

TEST(SourceManager, LineColumnOfOffsets) {
    SourceManager sm;
    FileID f = sm.addBuffer("a.adr", "ab\ncd\n\nefg");
    EXPECT_EQ(sm.lineColumn(f, 0), (LineColumn{1, 1}));
    EXPECT_EQ(sm.lineColumn(f, 1), (LineColumn{1, 2}));
    EXPECT_EQ(sm.lineColumn(f, 2), (LineColumn{1, 3})); // the '\n' itself belongs to line 1
    EXPECT_EQ(sm.lineColumn(f, 3), (LineColumn{2, 1}));
    EXPECT_EQ(sm.lineColumn(f, 6), (LineColumn{3, 1})); // empty line
    EXPECT_EQ(sm.lineColumn(f, 7), (LineColumn{4, 1}));
    EXPECT_EQ(sm.lineColumn(f, 10), (LineColumn{4, 4})); // end of file
}

TEST(SourceManager, LineTextStripsTerminators) {
    SourceManager sm;
    FileID f = sm.addBuffer("a.adr", "one\r\ntwo\n\nlast");
    EXPECT_EQ(sm.lineCount(f), 4u);
    EXPECT_EQ(sm.lineText(f, 1), "one");
    EXPECT_EQ(sm.lineText(f, 2), "two");
    EXPECT_EQ(sm.lineText(f, 3), "");
    EXPECT_EQ(sm.lineText(f, 4), "last");
}

TEST(SourceManager, TrailingNewlineStartsAnEmptyLastLine) {
    SourceManager sm;
    FileID f = sm.addBuffer("a.adr", "x\n");
    EXPECT_EQ(sm.lineCount(f), 2u);
    EXPECT_EQ(sm.lineText(f, 2), "");
    EXPECT_EQ(sm.lineColumn(f, 2), (LineColumn{2, 1}));
}

TEST(SourceManager, EmptyBuffer) {
    SourceManager sm;
    FileID f = sm.addBuffer("empty.adr", "");
    EXPECT_EQ(sm.lineCount(f), 1u);
    EXPECT_EQ(sm.lineText(f, 1), "");
    EXPECT_EQ(sm.lineColumn(f, 0), (LineColumn{1, 1}));
}

TEST(SourceManager, SeveralBuffersAreIndependent) {
    SourceManager sm;
    FileID a = sm.addBuffer("a.adr", "aaa");
    FileID b = sm.addBuffer("b.adr", "b\nb");
    EXPECT_NE(a.value, b.value);
    EXPECT_EQ(sm.name(a), "a.adr");
    EXPECT_EQ(sm.name(b), "b.adr");
    EXPECT_EQ(sm.text(a), "aaa");
    EXPECT_EQ(sm.lineCount(b), 2u);
}

TEST(SourceManager, AddFileReadsFromDisk) {
    std::string path = testing::TempDir() + "alder_sm_test.adr";
    {
        std::ofstream out(path, std::ios::binary);
        out << "fn main() -> int:\n    return 0\n";
    }
    SourceManager sm;
    std::string error;
    auto f = sm.addFile(path, &error);
    ASSERT_TRUE(f.has_value()) << error;
    EXPECT_EQ(sm.name(*f), path);
    EXPECT_EQ(sm.lineText(*f, 2), "    return 0");
    std::remove(path.c_str());
}

TEST(SourceManager, AddFileReportsMissingFile) {
    SourceManager sm;
    std::string error;
    auto f = sm.addFile("/nonexistent/dir/nope.adr", &error);
    EXPECT_FALSE(f.has_value());
    EXPECT_NE(error.find("cannot open '/nonexistent/dir/nope.adr'"), std::string::npos);
}
