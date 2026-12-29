// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bounded_copy.h
 * @brief Copy a C string into a fixed buffer, truncated and always terminated
 *
 * The gateway had four file-local copies of this.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstring>

namespace PMHelpers
{

/**
 * @brief Copy @p src into @p dest: at most @p dest_size - 1 characters, then a terminator
 *
 * A nullptr @p src gives "". Nothing is written when @p dest is nullptr or @p dest_size is 0.
 * The bytes after the copied text are zeroed (strncpy).
 */
inline void copyBounded(char *dest, size_t dest_size, const char *src)
{
    if ((dest == nullptr) || (dest_size == 0U))
    {
        return;
    }

    if (src == nullptr)
    {
        dest[0] = '\0';
        return;
    }

    (void)std::strncpy(dest, src, dest_size - 1U);
    dest[dest_size - 1U] = '\0';
}

} // namespace PMHelpers
