// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

#include <concepts>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace Serialization {

template <typename T>
concept Container = requires(T t) {
    typename T::iterator;
    { t.begin() } -> std::same_as<typename T::iterator>;
    { t.end() } -> std::same_as<typename T::iterator>;
    { t.size() } -> std::convertible_to<std::size_t>;
};

struct Archive {
    void Alloc(size_t size) {
        container.resize(size);
    }

    void Grow(size_t size) {
        container.resize(container.size() + size);
    }

    void Merge(const Archive& ar) {
        container.insert(container.end(), ar.container.cbegin(), ar.container.cend());
        offset = container.size();
    }

    [[nodiscard]] size_t SizeBytes() const {
        return container.size();
    }

    u8* CurrPtr() {
        return container.data() + offset;
    }

    /// bbport: past the end (a cache blob shorter than its fields say: a writer bug, a layout change without a
    /// version bump) the archive is marked failed instead of asserting: every caller checks Failed() and drops the
    /// blob, so one bad blob in the cache can never stop every start.
    void Advance(size_t size) {
        if (!Has(size)) {
            failed = true;
            offset = u32(container.size());
            return;
        }
        offset += size;
    }

    /// bbport: `size` more bytes can be read (and nothing failed before).
    [[nodiscard]] bool Has(size_t size) const {
        return !failed && size <= container.size() - offset;
    }

    /// bbport: a read went past the end (the values read from then on are zero).
    [[nodiscard]] bool Failed() const {
        return failed;
    }

    void Fail() {
        failed = true;
    }

    std::vector<u8>&& TakeOff() {
        offset = 0;
        return std::move(container);
    }

    [[nodiscard]] bool IsEoS() const {
        return offset >= container.size();
    }

    Archive() = default;
    explicit Archive(std::vector<u8>&& v) : container{v} {}

private:
    u32 offset{};
    bool failed{};
    std::vector<u8> container{};

    friend struct Writer;
    friend struct Reader;
};

struct Writer {
    template <typename T>
    void Write(const T* ptr, size_t size) {
        if (ar.offset + size >= ar.container.size()) {
            ar.Grow(size);
        }
        std::memcpy(ar.CurrPtr(), reinterpret_cast<const void*>(ptr), size);
        ar.Advance(size);
    }

    template <typename T>
        requires(!Container<T>)
    void Write(const T& value) {
        const auto size = sizeof(value);
        Write(&value, size);
    }

    void Write(const auto& v) {
        Write(v.size());
        for (const auto& elem : v) {
            Write(elem);
        }
    }

    void Write(const std::string& s) {
        Write(s.size());
        Write(s.c_str(), s.size());
    }

    Writer() = delete;
    explicit Writer(Archive& ar_) : ar{ar_} {}

    Archive& ar;
};

struct Reader {
    template <typename T>
    void Read(T* ptr, size_t size) {
        if (!ar.Has(size)) {
            // bbport: a short blob: zeros, and the archive failed (Archive::Advance).
            std::memset(reinterpret_cast<void*>(ptr), 0, size);
            ar.Fail();
            return;
        }
        std::memcpy(reinterpret_cast<void*>(ptr), ar.CurrPtr(), size);
        ar.Advance(size);
    }

    template <typename T>
        requires(!Container<T>)
    void Read(T& value) {
        const auto size = sizeof(value);
        Read(&value, size);
    }

    void Read(auto& v) {
        size_t num_elements{};
        Read(num_elements);
        // bbport: every element takes at least a byte: a count over what is left is a damaged blob (not millions
        // of elements made before the end is found).
        if (!ar.Has(num_elements)) {
            ar.Fail();
            return;
        }
        for (size_t i = 0; i < num_elements && !ar.Failed(); ++i) {
            v.emplace_back();
            Read(v.back());
        }
    }

    void Read(std::string& s) {
        size_t length{};
        Read(length);
        if (!ar.Has(length)) {
            ar.Fail();
            return;
        }
        s.resize(length);
        Read(s.data(), length);
    }

    Reader() = delete;
    explicit Reader(Archive& ar_) : ar{ar_} {}

    Archive& ar;
};

} // namespace Serialization
