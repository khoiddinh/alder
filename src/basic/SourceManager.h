#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alder {

/// Identifies one source buffer owned by a SourceManager.
struct FileID {
    uint32_t value = 0;

    bool operator==(const FileID&) const = default;
};

/// A half-open byte range [begin, end) inside one source buffer.
/// An empty span (begin == end) marks a single position.
struct SourceSpan {
    FileID file;
    uint32_t begin = 0;
    uint32_t end = 0;

    static SourceSpan at(FileID file, uint32_t offset) { return {file, offset, offset}; }
    uint32_t length() const { return end - begin; }
    bool operator==(const SourceSpan&) const = default;
};

/// A 1-based line and column. Columns count bytes, so a tab is one column.
struct LineColumn {
    uint32_t line = 0;
    uint32_t column = 0;

    bool operator==(const LineColumn&) const = default;
};

/// Owns the text of every source buffer and maps byte offsets to lines and columns.
class SourceManager {
public:
    /// Read a file from disk. On failure returns nullopt and, if given, fills `error`.
    /// The file's ID, or an error message for the user.
    std::expected<FileID, std::string> addFile(const std::string& path);

    /// Register in-memory text under a display name (used by tests and the REPL-style tools).
    FileID addBuffer(std::string name, std::string text);

    const std::string& name(FileID file) const;
    std::string_view text(FileID file) const;
    /// The source text a span covers.
    std::string_view text(SourceSpan span) const { return text(span.file).substr(span.begin, span.length()); }

    /// Line and column of a byte offset. An offset equal to the buffer size is valid (end of file).
    LineColumn lineColumn(FileID file, uint32_t offset) const;

    /// Text of a 1-based line, without its line terminator ("\n" or "\r\n").
    std::string_view lineText(FileID file, uint32_t line) const;

    uint32_t lineCount(FileID file) const;

    /// A file of the standard library: a panic in its code is reported at the program's call
    /// into it.
    void markLibrary(FileID file) { buffers_.at(file.value).library = true; }
    bool isLibrary(FileID file) const { return file.value < buffers_.size() && buffers_[file.value].library; }

private:
    struct Buffer {
        std::string name;
        std::string text;
        std::vector<uint32_t> lineStarts; // byte offset where each line begins
        bool library = false;
    };

    const Buffer& buffer(FileID file) const;

    std::vector<Buffer> buffers_;
};

} // namespace alder
