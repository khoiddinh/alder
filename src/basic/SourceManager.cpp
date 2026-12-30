#include "basic/SourceManager.h"

#include <algorithm>
#include <cassert>
#include <fstream>
#include <sstream>

namespace alder {

std::optional<FileID> SourceManager::addFile(const std::string& path, std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (error) *error = "cannot open '" + path + "'";
        return std::nullopt;
    }
    std::ostringstream contents;
    contents << in.rdbuf();
    return addBuffer(path, contents.str());
}

FileID SourceManager::addBuffer(std::string name, std::string text) {
    Buffer buf{std::move(name), std::move(text), {0}};
    for (uint32_t i = 0; i < buf.text.size(); ++i) {
        if (buf.text[i] == '\n') buf.lineStarts.push_back(i + 1);
    }
    buffers_.push_back(std::move(buf));
    return FileID{static_cast<uint32_t>(buffers_.size() - 1)};
}

const SourceManager::Buffer& SourceManager::buffer(FileID file) const {
    assert(file.value < buffers_.size() && "unknown FileID");
    return buffers_[file.value];
}

const std::string& SourceManager::name(FileID file) const { return buffer(file).name; }

std::string_view SourceManager::text(FileID file) const { return buffer(file).text; }

LineColumn SourceManager::lineColumn(FileID file, uint32_t offset) const {
    const Buffer& buf = buffer(file);
    assert(offset <= buf.text.size() && "offset past end of buffer");
    // The last line start that is <= offset.
    auto it = std::upper_bound(buf.lineStarts.begin(), buf.lineStarts.end(), offset);
    uint32_t lineIndex = static_cast<uint32_t>(it - buf.lineStarts.begin()) - 1;
    return {lineIndex + 1, offset - buf.lineStarts[lineIndex] + 1};
}

std::string_view SourceManager::lineText(FileID file, uint32_t line) const {
    const Buffer& buf = buffer(file);
    assert(line >= 1 && line <= buf.lineStarts.size() && "line out of range");
    uint32_t begin = buf.lineStarts[line - 1];
    uint32_t end = line < buf.lineStarts.size() ? buf.lineStarts[line] : buf.text.size();
    std::string_view view(buf.text.data() + begin, end - begin);
    if (!view.empty() && view.back() == '\n') view.remove_suffix(1);
    if (!view.empty() && view.back() == '\r') view.remove_suffix(1);
    return view;
}

uint32_t SourceManager::lineCount(FileID file) const {
    return static_cast<uint32_t>(buffer(file).lineStarts.size());
}

} // namespace alder
