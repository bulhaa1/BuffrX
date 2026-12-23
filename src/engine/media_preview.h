// Viewing copies of footage WebView2 cannot decode (HEVC without Windows' codec pack): one clip, one
// finished Timeline chunk, or the chunk the Timeline is writing now (Live). The picture is decoded,
// scaled and encoded on the graphics card where it can be, and HDR stays HDR: a 10-bit source becomes
// 10-bit AV1, which WebView2 plays itself. The original is only read, never changed.
#pragma once

#include <functional>
#include <string>

#include "media_math.h"

namespace bx {

// Writes `job.output` from `job.input`. False with an empty `error` means this path does not take the
// file (an unusual sound or picture format) and the ordinary export should make the copy.
bool media_preview_copy(const ExportJob& job, const std::function<void(double)>& progress, std::string& encoder,
                        std::string& error);

// `--media-live`: follows the chunk the Timeline is writing. Each stdin line is `<input>\t<output>`; the
// answer is `LIVE_READY <output>` once the page can read the copy, or `LIVE_FAIL <output>\t<reason>`.
// It ends, deleting its copies, when stdin closes or nothing has been asked for a few seconds.
int media_live_main();

}  // namespace bx
