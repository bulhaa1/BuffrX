// See file_final.h: the system is the only one who knows whether a writer still holds the file. This is
// the same question the library asked before it ever handed a file to the decoder (it was a private
// helper in library_media.cpp); it is here now because the index has the same question to ask.
#include "file_final.h"

#include "../shared/fs.h"

namespace bx {

bool file_writer_closed(const std::string& path) { return fs::writer_closed(path); }

}  // namespace bx
