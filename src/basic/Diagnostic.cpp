#include "basic/Diagnostic.h"

#include <algorithm>
#include <cassert>
#include <cstdint>

namespace alder {

namespace {

constexpr const char* kReset = "\x1b[0m";
constexpr const char* kBold = "\x1b[1m";

const char* severityColor(Severity severity) {
    switch (severity) {
    case Severity::Error: return "\x1b[1;31m";   // bold red
    case Severity::Warning: return "\x1b[1;35m"; // bold magenta
    case Severity::Note: return "\x1b[1;36m";    // bold cyan
    case Severity::Help: return "\x1b[1;32m";    // bold green
    }
    return "";
}

std::string plural(size_t count, const char* word) {
    return std::to_string(count) + " " + word + (count == 1 ? "" : "s");
}

} // namespace

const char* severityName(Severity severity) {
    switch (severity) {
    case Severity::Error: return "error";
    case Severity::Warning: return "warning";
    case Severity::Note: return "note";
    case Severity::Help: return "help";
    }
    return "unknown";
}

// ---- DiagnosticBuilder ----

Diagnostic& DiagnosticBuilder::diagnostic() {
    return index_ == SIZE_MAX ? engine_.dropped_ : engine_.diagnostics_[index_];
}

DiagnosticBuilder& DiagnosticBuilder::note(SourceSpan span, std::string message) {
    diagnostic().children.push_back({Severity::Note, std::move(message), span, {}});
    return *this;
}

DiagnosticBuilder& DiagnosticBuilder::note(std::string message) {
    diagnostic().children.push_back({Severity::Note, std::move(message), std::nullopt, {}});
    return *this;
}

DiagnosticBuilder& DiagnosticBuilder::help(std::string message) {
    diagnostic().children.push_back({Severity::Help, std::move(message), std::nullopt, {}});
    return *this;
}

// ---- DiagnosticEngine ----

DiagnosticBuilder DiagnosticEngine::add(Severity severity, std::optional<SourceSpan> span, std::string message) {
    if (inInstance_ && (muted_ || severity != Severity::Error)) {
        dropped_ = {};
        return DiagnosticBuilder(*this, SIZE_MAX);
    }
    diagnostics_.push_back({severity, std::move(message), span, {}});
    if (inInstance_) diagnostics_.back().children.push_back({Severity::Note, instanceNote_, std::nullopt, {}});
    return DiagnosticBuilder(*this, diagnostics_.size() - 1);
}

DiagnosticBuilder DiagnosticEngine::error(SourceSpan span, std::string message) {
    return add(Severity::Error, span, std::move(message));
}

DiagnosticBuilder DiagnosticEngine::error(std::string message) {
    return add(Severity::Error, std::nullopt, std::move(message));
}

DiagnosticBuilder DiagnosticEngine::warning(SourceSpan span, std::string message) {
    return add(Severity::Warning, span, std::move(message));
}

DiagnosticBuilder DiagnosticEngine::warning(std::string message) {
    return add(Severity::Warning, std::nullopt, std::move(message));
}

size_t DiagnosticEngine::errorCount() const {
    return std::count_if(diagnostics_.begin(), diagnostics_.end(),
                         [](const Diagnostic& d) { return d.severity == Severity::Error; });
}

size_t DiagnosticEngine::warningCount() const {
    return std::count_if(diagnostics_.begin(), diagnostics_.end(),
                         [](const Diagnostic& d) { return d.severity == Severity::Warning; });
}

std::string DiagnosticEngine::render(const Diagnostic& diagnostic) const {
    std::string out = renderOne(diagnostic, /*isChild=*/false);
    for (const Diagnostic& child : diagnostic.children) out += renderOne(child, /*isChild=*/true);
    return out;
}

std::string DiagnosticEngine::renderOne(const Diagnostic& d, bool isChild) const {
    std::string out;
    const char* color = useColor_ ? severityColor(d.severity) : "";
    const char* bold = useColor_ ? kBold : "";
    const char* reset = useColor_ ? kReset : "";

    if (d.span) {
        // file:line:col: severity: message
        LineColumn lc = sources_.lineColumn(d.span->file, d.span->begin);
        out += bold;
        out += sources_.name(d.span->file) + ":" + std::to_string(lc.line) + ":" + std::to_string(lc.column) + ": ";
        out += reset;
    } else if (isChild) {
        out += "  "; // location-less notes and help lines are indented under their parent
    }
    out += color;
    out += severityName(d.severity);
    out += ":";
    out += reset;
    out += " ";
    out += bold;
    out += d.message;
    out += reset;
    out += "\n";

    if (d.span) out += renderSnippet(*d.span);
    return out;
}

std::string DiagnosticEngine::renderSnippet(SourceSpan span) const {
    std::string out;
    LineColumn lc = sources_.lineColumn(span.file, span.begin);
    std::string_view line = sources_.lineText(span.file, lc.line);

    std::string number = std::to_string(lc.line);
    size_t gutterWidth = std::max<size_t>(4, number.size());
    std::string gutter(gutterWidth, ' ');

    // "   12 | source text"
    out += std::string(gutterWidth - number.size(), ' ') + number + " | ";
    out += line;
    out += "\n";

    // "      |     ^~~~"  (tabs before the marker are copied so it lines up)
    out += gutter + " | ";
    size_t startCol = lc.column - 1;
    for (size_t i = 0; i < startCol; ++i) out += (i < line.size() && line[i] == '\t') ? '\t' : ' ';

    // Underline the span, but only on its first line.
    size_t restOfLine = startCol < line.size() ? line.size() - startCol : 0;
    size_t width = std::min<size_t>(span.length(), restOfLine);
    if (useColor_) out += severityColor(Severity::Error);
    out += '^';
    if (width > 1) out += std::string(width - 1, '~');
    if (useColor_) out += kReset;
    out += "\n";
    return out;
}

void DiagnosticEngine::printAll(std::ostream& os) const {
    // Print in source order (diagnostics without a location first): passes such as name
    // resolution don't visit the file strictly top to bottom.
    std::vector<const Diagnostic*> ordered;
    for (const Diagnostic& d : diagnostics_) ordered.push_back(&d);
    std::stable_sort(ordered.begin(), ordered.end(), [](const Diagnostic* a, const Diagnostic* b) {
        if (!a->span || !b->span) return !a->span && b->span;
        if (a->span->file.value != b->span->file.value) return a->span->file.value < b->span->file.value;
        return a->span->begin < b->span->begin;
    });
    for (const Diagnostic* d : ordered) os << render(*d);
    size_t errors = errorCount();
    size_t warnings = warningCount();
    if (errors == 0 && warnings == 0) return;
    std::string summary;
    if (errors > 0) summary += plural(errors, "error");
    if (errors > 0 && warnings > 0) summary += " and ";
    if (warnings > 0) summary += plural(warnings, "warning");
    os << summary << " generated.\n";
}

} // namespace alder
