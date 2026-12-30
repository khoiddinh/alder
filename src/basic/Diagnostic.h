#pragma once

#include "basic/SourceManager.h"

#include <cstddef>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace alder {

enum class Severity { Error, Warning, Note, Help };

const char* severityName(Severity severity);

/// One message, optionally pointing at source, with attached notes and help lines.
struct Diagnostic {
    Severity severity = Severity::Error;
    std::string message;
    std::optional<SourceSpan> span;
    std::vector<Diagnostic> children; // Note and Help entries, printed after the main message
};

class DiagnosticEngine;

/// Returned by DiagnosticEngine::error/warning so notes can be chained:
///   diags.error(span, "`x` is final").note(declSpan, "declared here").help("remove `final`");
class DiagnosticBuilder {
public:
    DiagnosticBuilder& note(SourceSpan span, std::string message);
    DiagnosticBuilder& note(std::string message);
    DiagnosticBuilder& help(std::string message);

private:
    friend class DiagnosticEngine;
    DiagnosticBuilder(DiagnosticEngine& engine, size_t index) : engine_(engine), index_(index) {}

    Diagnostic& diagnostic();

    DiagnosticEngine& engine_;
    size_t index_;
};

/// Collects diagnostics during compilation (instead of stopping at the first one)
/// and renders them in this format:
///
///   app.adr:3:5: error: `x` is final and can't be modified
///       3 |     x = 4
///         |     ^
///   app.adr:1:7: note: declared here
///       1 | final x = 3
///         |       ^
///     help: remove `final` to allow reassignment
class DiagnosticEngine {
public:
    explicit DiagnosticEngine(const SourceManager& sources) : sources_(sources) {}

    DiagnosticBuilder error(SourceSpan span, std::string message);
    DiagnosticBuilder error(std::string message); // no source location
    DiagnosticBuilder warning(SourceSpan span, std::string message);
    DiagnosticBuilder warning(std::string message);

    const std::vector<Diagnostic>& diagnostics() const { return diagnostics_; }
    size_t errorCount() const;
    size_t warningCount() const;
    bool hasErrors() const { return errorCount() > 0; }

    /// Render one diagnostic (and its children) as text.
    std::string render(const Diagnostic& diagnostic) const;

    /// Render every collected diagnostic, followed by a summary line if anything was reported.
    void printAll(std::ostream& os) const;

    /// ANSI colours in rendered output (the driver turns this on for terminals).
    void setUseColor(bool useColor) { useColor_ = useColor; }

    /// While checking a generic's copy for some type arguments: warnings were already given for
    /// the generic code, so they're dropped, and each error gets `note` saying which copy. With
    /// `mute`, errors are dropped too (when the generic code already failed).
    void beginInstance(std::string note, bool mute) {
        instanceNote_ = std::move(note);
        muted_ = mute;
        inInstance_ = true;
    }
    void endInstance() { inInstance_ = false; }

private:
    friend class DiagnosticBuilder;

    DiagnosticBuilder add(Severity severity, std::optional<SourceSpan> span, std::string message);
    std::string renderOne(const Diagnostic& diagnostic, bool isChild) const;
    std::string renderSnippet(SourceSpan span) const;

    const SourceManager& sources_;
    std::vector<Diagnostic> diagnostics_;
    bool useColor_ = false;
    bool inInstance_ = false;
    bool muted_ = false;
    std::string instanceNote_;
    Diagnostic dropped_; // where a dropped diagnostic's notes go
};

} // namespace alder
