// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fixed_storage.h
 * @brief Small fixed-capacity storage helpers for firmware runtime paths.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <array>
#include <cstddef>
#include <iterator>

namespace PMCore
{

template <typename T, size_t CAPACITY> class FixedVector
{
  public:
    bool pushBack(const T &value)
    {
        if (count_ >= CAPACITY)
        {
            return false;
        }
        items_[count_] = value;
        count_++;
        return true;
    }

    void eraseAt(size_t index)
    {
        if (index >= count_)
        {
            return;
        }
        for (size_t i = index; (i + 1U) < count_; i++)
        {
            items_[i] = items_[i + 1U];
        }
        count_--;
        items_[count_] = T{};
    }

    void clear()
    {
        for (size_t i = 0U; i < count_; i++)
        {
            items_[i] = T{};
        }
        count_ = 0U;
    }

    bool empty() const
    {
        return count_ == 0U;
    }

    size_t size() const
    {
        return count_;
    }

    size_t capacity() const
    {
        return CAPACITY;
    }

    T &operator[](size_t index)
    {
        return items_[index];
    }

    const T &operator[](size_t index) const
    {
        return items_[index];
    }

    T &back()
    {
        return items_[count_ - 1U];
    }

    const T &back() const
    {
        return items_[count_ - 1U];
    }

    T &front()
    {
        return items_[0U];
    }

    const T &front() const
    {
        return items_[0U];
    }

    T *begin()
    {
        return items_.data();
    }

    T *end()
    {
        return items_.data() + count_;
    }

    const T *begin() const
    {
        return items_.data();
    }

    const T *end() const
    {
        return items_.data() + count_;
    }

    std::reverse_iterator<T *> rbegin()
    {
        return std::reverse_iterator<T *>(end());
    }

    std::reverse_iterator<T *> rend()
    {
        return std::reverse_iterator<T *>(begin());
    }

    std::reverse_iterator<const T *> rbegin() const
    {
        return std::reverse_iterator<const T *>(end());
    }

    std::reverse_iterator<const T *> rend() const
    {
        return std::reverse_iterator<const T *>(begin());
    }

  private:
    std::array<T, CAPACITY> items_ = {};
    size_t count_ = 0U;
};

} // namespace PMCore
