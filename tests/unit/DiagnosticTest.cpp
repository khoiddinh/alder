#include "basic/Diagnostic.h"

#include <gtest/gtest.h>

#include <sstream>

using alder::DiagnosticEngine;
using alder::FileID;
using alder::Severity;
using alder::SourceManager;
using alder::SourceSpan;

namespace {

// Span covering the first occurrence of `needle` in the buffer.
SourceSpan spanOf(const SourceManager& sm, FileID f, std::string_view needle) {
    size_t pos = sm.text(f).find(needle);
    EXPECT_NE(pos, std::string_view::npos) << "needle not found: " << needle;
    return {f, static_cast<uint32_t>(pos), static_cast<uint32_t>(pos + needle.size())};
}

} // namespace

TEST(Diagnostic, SingleCaretForEmptySpan) {
    SourceManager sm;
    FileID f = sm.addBuffer("app.adr", "x = 1\ny = \n");
    DiagnosticEngine diags(sm);
    diags.error(SourceSpan::at(f, 10), "expected an expression");

    EXPECT_EQ(diags.render(diags.diagnostics()[0]), "app.adr:2:5: error: expected an expression\n"
                                                    "   2 | y = \n"
                                                    "     |     ^\n");
}

TEST(Diagnostic, UnderlinesMultiCharacterSpan) {
    SourceManager sm;
    FileID f = sm.addBuffer("app.adr", "total = totl + 1\n");
    DiagnosticEngine diags(sm);
    diags.error(spanOf(sm, f, "totl"), "undefined name `totl`");

    EXPECT_EQ(diags.render(diags.diagnostics()[0]), "app.adr:1:9: error: undefined name `totl`\n"
                                                    "   1 | total = totl + 1\n"
                                                    "     |         ^~~~\n");
}

TEST(Diagnostic, TabsBeforeTheSpanKeepTheMarkerAligned) {
    SourceManager sm;
    FileID f = sm.addBuffer("tabs.adr", "fn f() -> int:\n\t\treturn \"no\"\n");
    DiagnosticEngine diags(sm);
    diags.error(spanOf(sm, f, "\"no\""), "expected int, found string");

    EXPECT_EQ(diags.render(diags.diagnostics()[0]), "tabs.adr:2:10: error: expected int, found string\n"
                                                    "   2 | \t\treturn \"no\"\n"
                                                    "     | \t\t       ^~~~\n");
}

TEST(Diagnostic, MultiLineSpanUnderlinesToEndOfFirstLine) {
    SourceManager sm;
    FileID f = sm.addBuffer("m.adr", "x = add(1,\n        2)\n");
    DiagnosticEngine diags(sm);
    diags.error(spanOf(sm, f, "add(1,\n        2)"), "wrong call");

    EXPECT_EQ(diags.render(diags.diagnostics()[0]), "m.adr:1:5: error: wrong call\n"
                                                    "   1 | x = add(1,\n"
                                                    "     |     ^~~~~~\n");
}

TEST(Diagnostic, NotesAndHelpFollowTheError) {
    SourceManager sm;
    FileID f = sm.addBuffer("app.adr", "final x = 3\nx = 4\n");
    DiagnosticEngine diags(sm);
    diags.error(spanOf(sm, f, "x = 4"), "`x` is final and can't be reassigned")
        .note(SourceSpan{f, 6, 7}, "declared here") // the `x` in `final x = 3`
        .note("`final` values are deeply unmodifiable")
        .help("remove `final` to allow reassignment");

    EXPECT_EQ(diags.render(diags.diagnostics()[0]), "app.adr:2:1: error: `x` is final and can't be reassigned\n"
                                                    "   2 | x = 4\n"
                                                    "     | ^~~~~\n"
                                                    "app.adr:1:7: note: declared here\n"
                                                    "   1 | final x = 3\n"
                                                    "     |       ^\n"
                                                    "  note: `final` values are deeply unmodifiable\n"
                                                    "  help: remove `final` to allow reassignment\n");
}

TEST(Diagnostic, DiagnosticWithoutLocation) {
    SourceManager sm;
    DiagnosticEngine diags(sm);
    diags.error("no input files");
    EXPECT_EQ(diags.render(diags.diagnostics()[0]), "error: no input files\n");
}

TEST(Diagnostic, WideLineNumbersGrowTheGutter) {
    SourceManager sm;
    std::string text;
    for (int i = 0; i < 12345; ++i) text += "\n";
    text += "bad";
    FileID f = sm.addBuffer("big.adr", text);
    DiagnosticEngine diags(sm);
    diags.warning(spanOf(sm, f, "bad"), "suspicious");

    EXPECT_EQ(diags.render(diags.diagnostics()[0]), "big.adr:12346:1: warning: suspicious\n"
                                                    "12346 | bad\n"
                                                    "      | ^~~\n");
}

TEST(Diagnostic, CountsAndCollectsEverything) {
    SourceManager sm;
    FileID f = sm.addBuffer("a.adr", "a\nb\nc\n");
    DiagnosticEngine diags(sm);
    EXPECT_FALSE(diags.hasErrors());

    diags.error(SourceSpan::at(f, 0), "first");
    diags.warning(SourceSpan::at(f, 2), "second");
    diags.error(SourceSpan::at(f, 4), "third");

    EXPECT_TRUE(diags.hasErrors());
    EXPECT_EQ(diags.errorCount(), 2u);
    EXPECT_EQ(diags.warningCount(), 1u);
    ASSERT_EQ(diags.diagnostics().size(), 3u);
    EXPECT_EQ(diags.diagnostics()[1].severity, Severity::Warning);
    EXPECT_EQ(diags.diagnostics()[2].message, "third");

    std::ostringstream out;
    diags.printAll(out);
    EXPECT_NE(out.str().find("a.adr:1:1: error: first"), std::string::npos);
    EXPECT_NE(out.str().find("a.adr:3:1: error: third"), std::string::npos);
    EXPECT_TRUE(out.str().ends_with("2 errors and 1 warning generated.\n"));
}

TEST(Diagnostic, PrintAllIsSilentWhenEmpty) {
    SourceManager sm;
    DiagnosticEngine diags(sm);
    std::ostringstream out;
    diags.printAll(out);
    EXPECT_EQ(out.str(), "");
}

TEST(Diagnostic, ColorOutputWrapsSeverity) {
    SourceManager sm;
    DiagnosticEngine diags(sm);
    diags.setUseColor(true);
    diags.error("boom");
    std::string text = diags.render(diags.diagnostics()[0]);
    EXPECT_NE(text.find("\x1b[1;31merror:\x1b[0m"), std::string::npos);
}

TEST(Diagnostic, PrintAllSortsBySourcePosition) {
    SourceManager sm;
    FileID f = sm.addBuffer("app.adr", "a = 1\nb = 2\nc = 3\n");
    DiagnosticEngine diags(sm);
    diags.error(spanOf(sm, f, "c"), "third");
    diags.warning(spanOf(sm, f, "a"), "first");
    diags.error("no location");
    diags.error(spanOf(sm, f, "b"), "second");
    std::ostringstream out;
    diags.printAll(out);
    std::string text = out.str();
    size_t none = text.find("no location"), first = text.find("first"), second = text.find("second"),
           third = text.find("third");
    EXPECT_LT(none, first);
    EXPECT_LT(first, second);
    EXPECT_LT(second, third);
    // Stored order is unchanged.
    EXPECT_EQ(diags.diagnostics()[0].message, "third");
}
