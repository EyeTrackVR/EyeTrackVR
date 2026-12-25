// Numbers in packets and shared memory, whatever this computer's byte order. The caller checks the size
#pragma once
#include <cstddef>
#include <string>

namespace etvr::byte_order {

template <class T>
T load_be(const char* data) {
    T value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) value = static_cast<T>((value << 8) | static_cast<unsigned char>(data[i]));
    return value;
}
template <class T>
T load_le(const char* data) {
    T value = 0;
    for (size_t i = sizeof(T); i-- > 0;) value = static_cast<T>((value << 8) | static_cast<unsigned char>(data[i]));
    return value;
}
template <class T>
void append_be(std::string& out, T value) {
    for (size_t i = sizeof(T); i-- > 0;) out += static_cast<char>((value >> (8 * i)) & 0xFF);
}

}  // namespace etvr::byte_order
