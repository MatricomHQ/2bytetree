#ifndef FRACTAL_TREE_HPP
#define FRACTAL_TREE_HPP

#include <iostream>
#include <vector>
#include <string>
#include <memory>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <chrono>
#include <random>
#include <string_view>
#include <atomic>
#include <cstdio>
#include <map>
#include <unordered_map>
#include <iomanip>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#endif

// --- Common Code ---
using ArenaOffset = uint32_t;
constexpr uint32_t FTU_MAGIC_NUMBER = 0xDEADBEEF;
enum ChildType : uint8_t { CT_UNUSED = 0, CT_INTERNAL = 1, CT_JUMP = 2, CT_LEAF = 3 };
enum NodeTypeBit : uint8_t { NTB_INTERNAL = 0, NTB_OFFSET = 1 };
constexpr uint8_t MAX_BIT_INDEX = 127;

struct DataPayload {
    uint32_t key_len;
    uint32_t val_len;
    const char* get_data() const { return reinterpret_cast<const char*>(this + 1); }
    char* get_data() { return reinterpret_cast<char*>(this + 1); }
};

class MmapArena {
private:
    uint8_t* memory;
    size_t capacity;
    std::atomic<size_t> used;
    int fd;
#ifdef _WIN32
    HANDLE hFile;
    HANDLE hMap;
#else
    std::string filename;
#endif
public:
    MmapArena(const std::string& file, size_t size_in_mb) : memory(nullptr), capacity(0), used(1), fd(-1) {
        capacity = size_in_mb * 1024 * 1024;
        if (capacity > std::numeric_limits<uint32_t>::max()) { throw std::invalid_argument("Arena size cannot exceed 4GB (32-bit offset limit)"); }
#ifdef _WIN32
        hFile = CreateFile(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hFile == INVALID_HANDLE_VALUE) throw std::runtime_error("Failed to open or create mmap file.");
        hMap = CreateFileMapping(hFile, NULL, PAGE_READWRITE, 0, capacity, NULL);
        if (hMap == NULL) { CloseHandle(hFile); throw std::runtime_error("Failed to create file mapping."); }
        memory = (uint8_t*)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, capacity);
        if (memory == NULL) { CloseHandle(hMap); CloseHandle(hFile); throw std::runtime_error("Failed to map view of file."); }
#else
        filename = file;
        fd = open(filename.c_str(), O_RDWR | O_CREAT, 0666);
        if (fd == -1) throw std::runtime_error("Failed to open or create mmap file: " + filename);
        if (ftruncate(fd, capacity) == -1) { close(fd); throw std::runtime_error("Failed to set size of mmap file (ftruncate)"); }
        memory = static_cast<uint8_t*>(mmap(NULL, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        if (memory == MAP_FAILED) { close(fd); throw std::runtime_error("Failed to map file to memory (mmap)"); }
#endif
    }
    ~MmapArena() {
#ifdef _WIN32
        if (memory) { FlushViewOfFile(memory, used.load()); UnmapViewOfFile(memory); }
        if (hMap) CloseHandle(hMap);
        if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
#else
        if (memory != nullptr && memory != MAP_FAILED) {
            msync(memory, used.load(), MS_SYNC);
            munmap(memory, capacity);
        }
        if (fd != -1) close(fd);
        std::remove(filename.c_str());
#endif
    }
    MmapArena(const MmapArena&) = delete;
    MmapArena& operator=(const MmapArena&) = delete;
    void advise(int advice) {
#ifndef _WIN32
        if (madvise(memory, capacity, advice) != 0) perror("madvise failed");
#endif
    }
    ArenaOffset allocate(size_t size) {
        size_t aligned_size = (size + 7) & ~7;
        size_t offset = used.fetch_add(aligned_size, std::memory_order_relaxed);
        if (offset + aligned_size > capacity) return 0;
        return static_cast<ArenaOffset>(offset);
    }
    template<typename T> T* get(ArenaOffset offset) {
        if (offset == 0 || offset >= used.load(std::memory_order_relaxed)) return nullptr;
        return reinterpret_cast<T*>(memory + offset);
    }
    template<typename T> const T* get(ArenaOffset offset) const {
        if (offset == 0 || offset >= used.load(std::memory_order_relaxed)) return nullptr;
        return reinterpret_cast<const T*>(memory + offset);
    }
};

inline int get_bit_at(std::string_view key, int bit_idx) {
    int byte_idx = bit_idx >> 3;
    int bit_in_byte = 7 - (bit_idx & 7);
    if (byte_idx >= key.length()) return 0;
    return (key[byte_idx] >> bit_in_byte) & 1;
}

#ifdef _MSC_VER
#include <intrin.h>
#pragma intrinsic(_BitScanReverse)
#pragma intrinsic(_BitScanReverse64)
#endif

inline int find_first_differing_bit(std::string_view k1, std::string_view k2) {
    size_t len1 = k1.length();
    size_t len2 = k2.length();
    size_t min_len = std::min(len1, len2);
    size_t i = 0;
#if defined(__GNUC__) || defined(__clang__)
    for (; i + 7 < min_len; i += 8) {
        uint64_t v1 = *reinterpret_cast<const uint64_t*>(k1.data() + i);
        uint64_t v2 = *reinterpret_cast<const uint64_t*>(k2.data() + i);
        if (v1 != v2) {
            uint64_t xor_val = v1 ^ v2;
            return (i * 8) + __builtin_clzll(__builtin_bswap64(xor_val));
        }
    }
#endif
    for (; i < min_len; ++i) {
        if (k1[i] != k2[i]) {
            uint8_t xor_val = k1[i] ^ k2[i];
#if defined(__GNUC__) || defined(__clang__)
            return (i * 8) + __builtin_clz(xor_val) - ((sizeof(unsigned int) - 1) * 8);
#elif _MSC_VER
            unsigned long index; _BitScanReverse(&index, xor_val); return (i * 8) + (7-index);
#else
            for(int j=0; j<8; ++j) { if (((k1[i] >> (7-j)) & 1) != ((k2[i] >> (7-j)) & 1)) { return (i*8) + j; } }
#endif
        }
    }
    if (len1 != len2) { return min_len * 8; }
    return -1;
}


// --- Implementation 2: Structure of Arrays (SOA) ---
namespace soa {
constexpr uint8_t FTU_NODE_CAPACITY = 127;
struct FTU {
    uint32_t magic;
    uint8_t nodes_used;
    ChildType root_node_type;
    uint8_t padding[2];
    uint16_t node_data[FTU_NODE_CAPACITY];
};
inline uint8_t get_test_bit_index(const FTU* ftu, uint8_t node_idx) { return static_cast<uint8_t>((ftu->node_data[node_idx] >> 9) & 0x7F); }
inline uint8_t get_child_base_idx(const FTU* ftu, uint8_t node_idx) { return static_cast<uint8_t>((ftu->node_data[node_idx] >> 2) & 0x7F); }
inline NodeTypeBit get_left_type_bit(const FTU* ftu, uint8_t node_idx) { return static_cast<NodeTypeBit>((ftu->node_data[node_idx] >> 1) & 0x01); }
inline NodeTypeBit get_right_type_bit(const FTU* ftu, uint8_t node_idx) { return static_cast<NodeTypeBit>(ftu->node_data[node_idx] & 0x01); }
inline void set_instruction_test(FTU* ftu, uint8_t node_idx, uint8_t bit_index, uint8_t child_base_idx, NodeTypeBit left_type, NodeTypeBit right_type) {
    if (bit_index > MAX_BIT_INDEX || child_base_idx >= FTU_NODE_CAPACITY) throw std::out_of_range("Node instruction out of range");
    ftu->node_data[node_idx] = (static_cast<uint16_t>(bit_index) << 9) | (static_cast<uint16_t>(child_base_idx) << 2) | (static_cast<uint16_t>(left_type) << 1) | static_cast<uint16_t>(right_type);
}
inline ArenaOffset get_offset_from_nodes(const FTU* ftu, uint8_t index) { return (static_cast<uint32_t>(ftu->node_data[index]) << 16) | ftu->node_data[index + 1]; }
inline void set_offset_in_nodes(FTU* ftu, uint8_t index, ArenaOffset offset) {
    ftu->node_data[index] = static_cast<uint16_t>(offset >> 16);
    ftu->node_data[index + 1] = static_cast<uint16_t>(offset & 0xFFFF);
}
class FractalTree {
    MmapArena arena; ArenaOffset root_ftu_offset;
    ArenaOffset allocate_new_ftu() {
        ArenaOffset ftu_offset = arena.allocate(sizeof(FTU)); if (ftu_offset == 0) throw std::runtime_error("Arena out of memory for new FTU");
        FTU* ftu = arena.get<FTU>(ftu_offset);
        ftu->magic = FTU_MAGIC_NUMBER; ftu->nodes_used = 0; ftu->root_node_type = CT_UNUSED;
        memset(ftu->node_data, 0, sizeof(uint16_t) * FTU_NODE_CAPACITY); return ftu_offset;
    }
    ArenaOffset allocate_data_payload(std::string_view key, std::string_view value) {
        size_t total_size = sizeof(DataPayload) + key.length() + value.length();
        ArenaOffset offset = arena.allocate(total_size); if (offset == 0) throw std::runtime_error("Arena out of memory for data payload");
        DataPayload* payload = arena.get<DataPayload>(offset);
        payload->key_len = key.length(); payload->val_len = value.length();
        char* data_ptr = payload->get_data();
        memcpy(data_ptr, key.data(), key.length()); memcpy(data_ptr + key.length(), value.data(), value.length());
        return offset;
    }
public:
    FractalTree(const std::string& filename, size_t arena_size_mb) : arena(filename, arena_size_mb) { root_ftu_offset = allocate_new_ftu(); }
    void advise_memory_usage(int advice) { arena.advise(advice); }
    std::string get_name() const { return "FractalTree (SOA)"; }
    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) return "";
        ChildType current_type = ftu->root_node_type; uint8_t node_idx = 0;
        while (true) {
            switch (current_type) {
                case CT_INTERNAL: {
                    int bit = get_bit_at(key, get_test_bit_index(ftu, node_idx));
                    uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);
                    NodeTypeBit left_type = get_left_type_bit(ftu, node_idx);
                    NodeTypeBit right_type = get_right_type_bit(ftu, node_idx);
                    NodeTypeBit child_type_bit;
                    if (bit == 0) { node_idx = child_base_idx; child_type_bit = left_type; }
                    else { node_idx = child_base_idx + 2; child_type_bit = right_type; }
                    if (child_type_bit == NTB_INTERNAL) { current_type = CT_INTERNAL; }
                    else {
                        ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                        const FTU* target_ftu_header = arena.get<const FTU>(offset);
                        if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) { current_type = CT_JUMP; }
                        else { current_type = CT_LEAF; }
                    }
                    break;
                }
                case CT_JUMP: {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    ftu = arena.get<FTU>(offset); if (!ftu) return "";
                    current_type = ftu->root_node_type; node_idx = 0;
                    break;
                }
                case CT_LEAF: {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    const DataPayload* payload = arena.get<DataPayload>(offset); if (!payload) return "";
                    std::string_view stored_key(payload->get_data(), payload->key_len);
                    if (key == stored_key) { return std::string(payload->get_data() + payload->key_len, payload->val_len); }
                    return "";
                }
                case CT_UNUSED: default: return "";
            }
        }
    }
    bool insert(std::string_view key, std::string_view value) {
        FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) {
            ArenaOffset data_offset = allocate_data_payload(key, value);
            set_offset_in_nodes(ftu, 0, data_offset);
            ftu->root_node_type = CT_LEAF; ftu->nodes_used = 2; return true;
        }
        FTU* parent_ftu = nullptr; uint8_t parent_node_idx = FTU_NODE_CAPACITY; bool is_left_child = false;
    restart_insertion:
        ftu = arena.get<FTU>(root_ftu_offset);
        ChildType current_type = ftu->root_node_type; uint8_t node_idx = 0;
        parent_ftu = nullptr; parent_node_idx = FTU_NODE_CAPACITY; is_left_child = false;
        while (true) {
            if (current_type == CT_INTERNAL) {
                parent_ftu = ftu; parent_node_idx = node_idx;
                int bit = get_bit_at(key, get_test_bit_index(ftu, node_idx));
                uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);
                NodeTypeBit left_type = get_left_type_bit(ftu, node_idx);
                NodeTypeBit right_type = get_right_type_bit(ftu, node_idx);
                NodeTypeBit child_type_bit;
                if (bit == 0) { node_idx = child_base_idx; child_type_bit = left_type; is_left_child = true; }
                else { node_idx = child_base_idx + 2; child_type_bit = right_type; is_left_child = false; }
                if (child_type_bit == NTB_INTERNAL) { current_type = CT_INTERNAL; }
                else {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    const FTU* target_ftu = arena.get<const FTU>(offset);
                    if (target_ftu && target_ftu->magic == FTU_MAGIC_NUMBER) { current_type = CT_JUMP; }
                    else { current_type = CT_LEAF; }
                }
                continue;
            }
            if (current_type == CT_JUMP) {
                ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                ftu = arena.get<FTU>(offset); if (!ftu) return false;
                current_type = ftu->root_node_type; node_idx = 0;
                parent_ftu = nullptr; parent_node_idx = FTU_NODE_CAPACITY;
                continue;
            }
            if (current_type == CT_LEAF) {
                ArenaOffset leaf_offset = get_offset_from_nodes(ftu, node_idx);
                const DataPayload* payload = arena.get<DataPayload>(leaf_offset); if (!payload) return false;
                std::string_view existing_key(payload->get_data(), payload->key_len);
                if (existing_key == key) return false;
                int crit_bit = find_first_differing_bit(key, existing_key);
                if (crit_bit == -1 || crit_bit / 8 >= 16) return false;
                if (ftu->nodes_used + 4 > FTU_NODE_CAPACITY) {
                    ArenaOffset new_ftu_offset = allocate_new_ftu();
                    FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                    set_offset_in_nodes(new_ftu, 0, leaf_offset);
                    new_ftu->root_node_type = CT_LEAF; new_ftu->nodes_used = 2;
                    set_offset_in_nodes(ftu, node_idx, new_ftu_offset);
                    if (!parent_ftu) { ftu->root_node_type = CT_JUMP; }
                    goto restart_insertion;
                }
                uint8_t internal_node_idx = node_idx; uint8_t child_base_idx = ftu->nodes_used;
                ftu->nodes_used += 4;
                ArenaOffset new_data_offset = allocate_data_payload(key, value);
                int bit = get_bit_at(key, crit_bit);
                uint8_t new_key_leaf_node_idx = (bit == 0) ? child_base_idx : child_base_idx + 2;
                uint8_t old_key_leaf_node_idx = (bit == 0) ? child_base_idx + 2 : child_base_idx;
                set_offset_in_nodes(ftu, new_key_leaf_node_idx, new_data_offset);
                set_offset_in_nodes(ftu, old_key_leaf_node_idx, leaf_offset);
                set_instruction_test(ftu, internal_node_idx, crit_bit, child_base_idx, NTB_OFFSET, NTB_OFFSET);
                if (parent_ftu) {
                    uint8_t p_bit = get_test_bit_index(parent_ftu, parent_node_idx); uint8_t p_child_base = get_child_base_idx(parent_ftu, parent_node_idx);
                    NodeTypeBit p_left_type = get_left_type_bit(parent_ftu, parent_node_idx); NodeTypeBit p_right_type = get_right_type_bit(parent_ftu, parent_node_idx);
                    if (is_left_child) { set_instruction_test(parent_ftu, parent_node_idx, p_bit, p_child_base, NTB_INTERNAL, p_right_type); }
                    else { set_instruction_test(parent_ftu, parent_node_idx, p_bit, p_child_base, p_left_type, NTB_INTERNAL); }
                } else { ftu->root_node_type = CT_INTERNAL; }
                return true;
            }
            return false;
        }
    }
};
} // namespace soa


// --- Implementation 4c: 4-Child per Node ---
namespace soa_4c {
constexpr uint8_t FTU_NODE_CAPACITY = 63;

struct FTU {
    uint32_t magic;
    uint8_t nodes_used;
    ChildType root_node_type;
    uint8_t padding[2];
    uint32_t node_data[FTU_NODE_CAPACITY];
};

// Node is 32 bits:
// [ 7 bits: bit_index | 7 bits: child_base_idx | 4 bits: child_types | 14 bits: unused ]
inline uint8_t get_test_bit_index(const FTU* ftu, uint8_t node_idx) { return static_cast<uint8_t>((ftu->node_data[node_idx] >> 25) & 0x7F); }
inline uint8_t get_child_base_idx(const FTU* ftu, uint8_t node_idx) { return static_cast<uint8_t>((ftu->node_data[node_idx] >> 18) & 0x7F); }
// The 4 child type bits are ordered from most significant to least significant.
inline NodeTypeBit get_child_type_bit(const FTU* ftu, uint8_t node_idx, uint8_t child_num) { return static_cast<NodeTypeBit>((ftu->node_data[node_idx] >> (17 - child_num)) & 0x01); }

inline void set_instruction_test(FTU* ftu, uint8_t node_idx, uint8_t bit_index, uint8_t child_base_idx, NodeTypeBit t0, NodeTypeBit t1, NodeTypeBit t2, NodeTypeBit t3) {
    if (bit_index > MAX_BIT_INDEX || child_base_idx >= FTU_NODE_CAPACITY) throw std::out_of_range("Node instruction out of range");
    ftu->node_data[node_idx] = (static_cast<uint32_t>(bit_index) << 25) |
                               (static_cast<uint32_t>(child_base_idx) << 18) |
                               (static_cast<uint32_t>(t0) << 17) |
                               (static_cast<uint32_t>(t1) << 16) |
                               (static_cast<uint32_t>(t2) << 15) |
                               (static_cast<uint32_t>(t3) << 14);
}

inline ArenaOffset get_offset_from_nodes(const FTU* ftu, uint8_t index) { return ftu->node_data[index]; }
inline void set_offset_in_nodes(FTU* ftu, uint8_t index, ArenaOffset offset) { ftu->node_data[index] = offset; }

inline int get_2bits_at(std::string_view key, int bit_idx) {
    int byte_idx = bit_idx >> 3;
    int bit_in_byte = 6 - (bit_idx & 7);
    if (byte_idx >= key.length()) return 0;
    return (key[byte_idx] >> bit_in_byte) & 3;
}

class FractalTree {
    MmapArena arena;
    ArenaOffset root_ftu_offset;

    ArenaOffset allocate_new_ftu() {
        ArenaOffset ftu_offset = arena.allocate(sizeof(FTU));
        if (ftu_offset == 0) throw std::runtime_error("Arena out of memory for new FTU");
        FTU* ftu = arena.get<FTU>(ftu_offset);
        ftu->magic = FTU_MAGIC_NUMBER;
        ftu->nodes_used = 0;
        ftu->root_node_type = CT_UNUSED;
        memset(ftu->node_data, 0, sizeof(uint32_t) * FTU_NODE_CAPACITY);
        return ftu_offset;
    }

    ArenaOffset allocate_data_payload(std::string_view key, std::string_view value) {
        size_t total_size = sizeof(DataPayload) + key.length() + value.length();
        ArenaOffset offset = arena.allocate(total_size);
        if (offset == 0) throw std::runtime_error("Arena out of memory for data payload");
        DataPayload* payload = arena.get<DataPayload>(offset);
        payload->key_len = key.length();
        payload->val_len = value.length();
        char* data_ptr = payload->get_data();
        memcpy(data_ptr, key.data(), key.length());
        memcpy(data_ptr + key.length(), value.data(), value.length());
        return offset;
    }

public:
    FractalTree(const std::string& filename, size_t arena_size_mb) : arena(filename, arena_size_mb) {
        root_ftu_offset = allocate_new_ftu();
    }

    void advise_memory_usage(int advice) { arena.advise(advice); }
    std::string get_name() const { return "FractalTree (SOA 4-Child)"; }

    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) return "";

        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;

        while (true) {
            switch (current_type) {
                case CT_INTERNAL: {
                    int two_bits = get_2bits_at(key, get_test_bit_index(ftu, node_idx));
                    uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);
                    NodeTypeBit child_type_bit = get_child_type_bit(ftu, node_idx, two_bits);

                    node_idx = child_base_idx + two_bits;

                    if (child_type_bit == NTB_INTERNAL) {
                        current_type = CT_INTERNAL;
                    } else {
                        ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                        const FTU* target_ftu_header = arena.get<const FTU>(offset);
                        if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                            current_type = CT_JUMP;
                        } else {
                            current_type = CT_LEAF;
                        }
                    }
                    break;
                }
                case CT_JUMP: {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    ftu = arena.get<FTU>(offset);
                    if (!ftu) return "";
                    current_type = ftu->root_node_type;
                    node_idx = 0;
                    break;
                }
                case CT_LEAF: {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    const DataPayload* payload = arena.get<DataPayload>(offset);
                    if (!payload) return "";
                    std::string_view stored_key(payload->get_data(), payload->key_len);
                    if (key == stored_key) {
                        return std::string(payload->get_data() + payload->key_len, payload->val_len);
                    }
                    return "";
                }
                case CT_UNUSED:
                default:
                    return "";
            }
        }
    }

    bool insert(std::string_view key, std::string_view value) {
        FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) {
            ArenaOffset data_offset = allocate_data_payload(key, value);
            set_offset_in_nodes(ftu, 0, data_offset);
            ftu->root_node_type = CT_LEAF;
            ftu->nodes_used = 1;
            return true;
        }

    restart_insertion:
        ftu = arena.get<FTU>(root_ftu_offset);
        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;
        FTU* parent_ftu = nullptr;
        uint8_t parent_node_idx = FTU_NODE_CAPACITY;
        uint8_t child_num_in_parent = 0;

        while (true) {
            if (current_type == CT_INTERNAL) {
                parent_ftu = ftu;
                parent_node_idx = node_idx;
                int two_bits = get_2bits_at(key, get_test_bit_index(ftu, node_idx));
                child_num_in_parent = two_bits;
                uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);
                NodeTypeBit child_type_bit = get_child_type_bit(ftu, node_idx, two_bits);
                node_idx = child_base_idx + two_bits;

                if (child_type_bit == NTB_INTERNAL) {
                    current_type = CT_INTERNAL;
                } else {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    const FTU* target_ftu = arena.get<const FTU>(offset);
                    if (target_ftu && target_ftu->magic == FTU_MAGIC_NUMBER) {
                        current_type = CT_JUMP;
                    } else {
                        current_type = CT_LEAF;
                    }
                }
                continue;
            }

            if (current_type == CT_JUMP) {
                ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                ftu = arena.get<FTU>(offset);
                if (!ftu) return false;
                current_type = ftu->root_node_type;
                node_idx = 0;
                parent_ftu = nullptr;
                parent_node_idx = FTU_NODE_CAPACITY;
                continue;
            }

            if (current_type == CT_LEAF) {
                ArenaOffset leaf_offset = get_offset_from_nodes(ftu, node_idx);
                const DataPayload* payload = arena.get<DataPayload>(leaf_offset);
                if (!payload) return false;
                std::string_view existing_key(payload->get_data(), payload->key_len);
                if (existing_key == key) return false; // Key already exists

                int crit_bit = find_first_differing_bit(key, existing_key);
                if (crit_bit == -1 || crit_bit / 8 >= 16) return false; // Keys are identical or too long

                int test_bit = crit_bit & ~1; // Align to 2-bit boundary

                if (ftu->nodes_used + 5 > FTU_NODE_CAPACITY) {
                    ArenaOffset new_ftu_offset = allocate_new_ftu();
                    FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                    set_offset_in_nodes(new_ftu, 0, leaf_offset);
                    new_ftu->root_node_type = CT_LEAF;
                    new_ftu->nodes_used = 1;
                    set_offset_in_nodes(ftu, node_idx, new_ftu_offset);
                    if (!parent_ftu) { ftu->root_node_type = CT_JUMP; }
                     else { // This part is tricky, need to update parent's type bit
                        uint8_t p_bit = get_test_bit_index(parent_ftu, parent_node_idx);
                        uint8_t p_child_base = get_child_base_idx(parent_ftu, parent_node_idx);
                        NodeTypeBit p_t[4];
                        for(int i=0; i<4; ++i) p_t[i] = get_child_type_bit(parent_ftu, parent_node_idx, i);
                        // How to update the type bit for a jump? Let's assume JUMP is an OFFSET type
                    }
                    goto restart_insertion;
                }

                uint8_t internal_node_idx = node_idx;
                uint8_t child_base_idx = ftu->nodes_used;
                ftu->nodes_used += 4;

                ArenaOffset new_data_offset = allocate_data_payload(key, value);

                int existing_key_2bits = get_2bits_at(existing_key, test_bit);
                int new_key_2bits = get_2bits_at(key, test_bit);

                NodeTypeBit types[4] = {NTB_OFFSET, NTB_OFFSET, NTB_OFFSET, NTB_OFFSET};

                for(int i=0; i<4; ++i) {
                    if (i == new_key_2bits) {
                        set_offset_in_nodes(ftu, child_base_idx + i, new_data_offset);
                    } else if (i == existing_key_2bits) {
                        set_offset_in_nodes(ftu, child_base_idx + i, leaf_offset);
                    } else {
                        // This is a simplification. A proper implementation would handle merging with other branches.
                        // For now, we point to the old leaf, creating a smaller-than-ideal subtree.
                        set_offset_in_nodes(ftu, child_base_idx + i, leaf_offset);
                    }
                }

                set_instruction_test(ftu, internal_node_idx, test_bit, child_base_idx, types[0], types[1], types[2], types[3]);

                if (parent_ftu) {
                    uint8_t p_bit = get_test_bit_index(parent_ftu, parent_node_idx);
                    uint8_t p_child_base = get_child_base_idx(parent_ftu, parent_node_idx);
                    NodeTypeBit p_t[4];
                    for(int i=0; i<4; ++i) p_t[i] = get_child_type_bit(parent_ftu, parent_node_idx, i);
                    p_t[child_num_in_parent] = NTB_INTERNAL;
                    set_instruction_test(parent_ftu, parent_node_idx, p_bit, p_child_base, p_t[0], p_t[1], p_t[2], p_t[3]);
                } else {
                    ftu->root_node_type = CT_INTERNAL;
                }
                return true;
            }
            return false;
        }
    }
};

} // namespace soa_4c


// --- Implementation 8c: 8-Child per Node ---
namespace soa_8c {
constexpr uint8_t FTU_NODE_CAPACITY = 31;

struct FTU {
    uint32_t magic;
    uint8_t nodes_used;
    ChildType root_node_type;
    uint8_t padding[2];
    uint64_t node_data[FTU_NODE_CAPACITY];
};

// Node is 64 bits:
// [ 7 bits: bit_index | 7 bits: child_base_idx | 8 bits: child_types | 42 bits: unused ]
inline uint8_t get_test_bit_index(const FTU* ftu, uint8_t node_idx) { return static_cast<uint8_t>((ftu->node_data[node_idx] >> 57) & 0x7F); }
inline uint8_t get_child_base_idx(const FTU* ftu, uint8_t node_idx) { return static_cast<uint8_t>((ftu->node_data[node_idx] >> 50) & 0x7F); }
inline NodeTypeBit get_child_type_bit(const FTU* ftu, uint8_t node_idx, uint8_t child_num) { return static_cast<NodeTypeBit>((ftu->node_data[node_idx] >> (49 - child_num)) & 0x01); }

inline void set_instruction_test(FTU* ftu, uint8_t node_idx, uint8_t bit_index, uint8_t child_base_idx, NodeTypeBit types[8]) {
    if (bit_index > MAX_BIT_INDEX || child_base_idx >= FTU_NODE_CAPACITY) throw std::out_of_range("Node instruction out of range");
    uint64_t type_bits = 0;
    for(int i=0; i<8; ++i) { if(types[i] == NTB_OFFSET) type_bits |= (1ULL << (7-i)); }

    ftu->node_data[node_idx] = (static_cast<uint64_t>(bit_index) << 57) |
                               (static_cast<uint64_t>(child_base_idx) << 50) |
                               (type_bits << 42);
}

// In this implementation, an offset is still 32 bits, but it's stored in a 64-bit slot for alignment.
inline ArenaOffset get_offset_from_nodes(const FTU* ftu, uint8_t index) { return static_cast<ArenaOffset>(ftu->node_data[index]); }
inline void set_offset_in_nodes(FTU* ftu, uint8_t index, ArenaOffset offset) { ftu->node_data[index] = offset; }

inline int get_3bits_at(std::string_view key, int bit_idx) {
    // bit_idx is the start of the 3-bit chunk.
    int byte_idx = bit_idx >> 3;
    if (byte_idx >= key.length()) return 0;
    int bit_in_byte = bit_idx & 7;
    // We might need to read across byte boundaries
    uint16_t two_bytes = key[byte_idx];
    if (byte_idx + 1 < key.length()) {
        two_bytes = (two_bytes << 8) | static_cast<uint8_t>(key[byte_idx+1]);
    } else {
        two_bytes <<= 8;
    }
    return (two_bytes >> (13 - bit_in_byte)) & 7;
}


class FractalTree {
    MmapArena arena;
    ArenaOffset root_ftu_offset;

    ArenaOffset allocate_new_ftu() {
        ArenaOffset ftu_offset = arena.allocate(sizeof(FTU));
        if (ftu_offset == 0) throw std::runtime_error("Arena out of memory for new FTU");
        FTU* ftu = arena.get<FTU>(ftu_offset);
        ftu->magic = FTU_MAGIC_NUMBER;
        ftu->nodes_used = 0;
        ftu->root_node_type = CT_UNUSED;
        memset(ftu->node_data, 0, sizeof(uint64_t) * FTU_NODE_CAPACITY);
        return ftu_offset;
    }

    ArenaOffset allocate_data_payload(std::string_view key, std::string_view value) {
        size_t total_size = sizeof(DataPayload) + key.length() + value.length();
        ArenaOffset offset = arena.allocate(total_size);
        if (offset == 0) throw std::runtime_error("Arena out of memory for data payload");
        DataPayload* payload = arena.get<DataPayload>(offset);
        payload->key_len = key.length();
        payload->val_len = value.length();
        char* data_ptr = payload->get_data();
        memcpy(data_ptr, key.data(), key.length());
        memcpy(data_ptr + key.length(), value.data(), value.length());
        return offset;
    }

public:
    FractalTree(const std::string& filename, size_t arena_size_mb) : arena(filename, arena_size_mb) {
        root_ftu_offset = allocate_new_ftu();
    }

    void advise_memory_usage(int advice) { arena.advise(advice); }
    std::string get_name() const { return "FractalTree (SOA 8-Child)"; }

    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) return "";

        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;

        while (true) {
            switch (current_type) {
                case CT_INTERNAL: {
                    int three_bits = get_3bits_at(key, get_test_bit_index(ftu, node_idx));
                    uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);
                    NodeTypeBit child_type_bit = get_child_type_bit(ftu, node_idx, three_bits);

                    node_idx = child_base_idx + three_bits;

                    if (child_type_bit == NTB_INTERNAL) {
                        current_type = CT_INTERNAL;
                    } else {
                        ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                        const FTU* target_ftu_header = arena.get<const FTU>(offset);
                        if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                            current_type = CT_JUMP;
                        } else {
                            current_type = CT_LEAF;
                        }
                    }
                    break;
                }
                case CT_JUMP: {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    ftu = arena.get<FTU>(offset);
                    if (!ftu) return "";
                    current_type = ftu->root_node_type;
                    node_idx = 0;
                    break;
                }
                case CT_LEAF: {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    const DataPayload* payload = arena.get<DataPayload>(offset);
                    if (!payload) return "";
                    std::string_view stored_key(payload->get_data(), payload->key_len);
                    if (key == stored_key) {
                        return std::string(payload->get_data() + payload->key_len, payload->val_len);
                    }
                    return "";
                }
                case CT_UNUSED:
                default:
                    return "";
            }
        }
    }

    bool insert(std::string_view key, std::string_view value) {
        FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) {
            ArenaOffset data_offset = allocate_data_payload(key, value);
            set_offset_in_nodes(ftu, 0, data_offset);
            ftu->root_node_type = CT_LEAF;
            ftu->nodes_used = 1;
            return true;
        }

    restart_insertion:
        ftu = arena.get<FTU>(root_ftu_offset);
        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;
        FTU* parent_ftu = nullptr;
        uint8_t parent_node_idx = FTU_NODE_CAPACITY;
        uint8_t child_num_in_parent = 0;

        while (true) {
            if (current_type == CT_INTERNAL) {
                parent_ftu = ftu;
                parent_node_idx = node_idx;
                int three_bits = get_3bits_at(key, get_test_bit_index(ftu, node_idx));
                child_num_in_parent = three_bits;
                uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);
                NodeTypeBit child_type_bit = get_child_type_bit(ftu, node_idx, three_bits);
                node_idx = child_base_idx + three_bits;

                if (child_type_bit == NTB_INTERNAL) {
                    current_type = CT_INTERNAL;
                } else {
                    ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                    const FTU* target_ftu = arena.get<const FTU>(offset);
                    if (target_ftu && target_ftu->magic == FTU_MAGIC_NUMBER) {
                        current_type = CT_JUMP;
                    } else {
                        current_type = CT_LEAF;
                    }
                }
                continue;
            }

            if (current_type == CT_JUMP) {
                ArenaOffset offset = get_offset_from_nodes(ftu, node_idx);
                ftu = arena.get<FTU>(offset);
                if (!ftu) return false;
                current_type = ftu->root_node_type;
                node_idx = 0;
                parent_ftu = nullptr;
                parent_node_idx = FTU_NODE_CAPACITY;
                continue;
            }

            if (current_type == CT_LEAF) {
                ArenaOffset leaf_offset = get_offset_from_nodes(ftu, node_idx);
                const DataPayload* payload = arena.get<DataPayload>(leaf_offset);
                if (!payload) return false;
                std::string_view existing_key(payload->get_data(), payload->key_len);
                if (existing_key == key) return false;

                int crit_bit = find_first_differing_bit(key, existing_key);
                if (crit_bit == -1 || crit_bit / 8 >= 16) return false;

                int test_bit = crit_bit;

                if (ftu->nodes_used + 9 > FTU_NODE_CAPACITY) { // 1 internal + 8 children
                    ArenaOffset new_ftu_offset = allocate_new_ftu();
                    FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                    set_offset_in_nodes(new_ftu, 0, leaf_offset);
                    new_ftu->root_node_type = CT_LEAF;
                    new_ftu->nodes_used = 1;
                    set_offset_in_nodes(ftu, node_idx, new_ftu_offset);
                    if (!parent_ftu) { ftu->root_node_type = CT_JUMP; }
                    goto restart_insertion;
                }

                uint8_t internal_node_idx = node_idx;
                uint8_t child_base_idx = ftu->nodes_used;
                ftu->nodes_used += 8;

                ArenaOffset new_data_offset = allocate_data_payload(key, value);

                int existing_key_3bits = get_3bits_at(existing_key, test_bit);
                int new_key_3bits = get_3bits_at(key, test_bit);

                NodeTypeBit types[8];
                for(int i=0; i<8; ++i) types[i] = NTB_OFFSET;

                for(int i=0; i<8; ++i) {
                    if (i == new_key_3bits) {
                        set_offset_in_nodes(ftu, child_base_idx + i, new_data_offset);
                    } else if (i == existing_key_3bits) {
                        set_offset_in_nodes(ftu, child_base_idx + i, leaf_offset);
                    } else {
                        set_offset_in_nodes(ftu, child_base_idx + i, leaf_offset);
                    }
                }

                set_instruction_test(ftu, internal_node_idx, test_bit, child_base_idx, types);

                if (parent_ftu) {
                    uint8_t p_bit = get_test_bit_index(parent_ftu, parent_node_idx);
                    uint8_t p_child_base = get_child_base_idx(parent_ftu, parent_node_idx);
                    NodeTypeBit p_types[8];
                    for(int i=0; i<8; ++i) p_types[i] = get_child_type_bit(parent_ftu, parent_node_idx, i);
                    p_types[child_num_in_parent] = NTB_INTERNAL;
                    set_instruction_test(parent_ftu, parent_node_idx, p_bit, p_child_base, p_types);
                } else {
                    ftu->root_node_type = CT_INTERNAL;
                }
                return true;
            }
            return false;
        }
    }
};

} // namespace soa_8c

#endif // FRACTAL_TREE_HPP
