#pragma once

#include "file_type.h"
#include <windows.h>

namespace station::home_drag {
// Each kind and the folder retain one cursor. Changing DPI or count replaces it.
HCURSOR file_cursor(FileKind kind, UINT dpi, int count = 1, bool directory = false);
} // namespace station::home_drag
