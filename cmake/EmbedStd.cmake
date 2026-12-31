# Writes OUT: a C++ file with every `.adr` file under STD_DIR as a string, so `alderc` carries
# its standard library (run at build time; see CMakeLists.txt).
file(GLOB_RECURSE files RELATIVE "${STD_DIR}" "${STD_DIR}/*.adr")
list(SORT files)
set(body "")
foreach(f IN LISTS files)
  file(READ "${STD_DIR}/${f}" text)
  string(APPEND body "    {\"${f}\", R\"__alder_std__(${text})__alder_std__\"},\n")
endforeach()
file(WRITE "${OUT}.tmp" "// Generated from std/ by cmake/EmbedStd.cmake; don't edit.
#include \"sema/EmbeddedStd.h\"

namespace alder {

std::span<const EmbeddedFile> embeddedStd() {
    static const EmbeddedFile files[] = {
${body}    {nullptr, nullptr},
    };
    return {files, std::size(files) - 1};
}

} // namespace alder
")
file(COPY_FILE "${OUT}.tmp" "${OUT}" ONLY_IF_DIFFERENT)
