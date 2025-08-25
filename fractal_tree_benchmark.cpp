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
constexpr uint8_t FTU_NODE_CAPACITY = 127;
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
    size_t get_used_space() const { return used.load(std::memory_order_relaxed); }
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
    size_t byte_idx = bit_idx >> 3;
    int bit_in_byte = 7 - (bit_idx & 7);
    if (byte_idx >= key.length()) return 0;
    return (key[byte_idx] >> bit_in_byte) & 1;
}

inline int get_bits_at(std::string_view key, int bit_idx, int num_bits) {
    int result = 0;
    for (int i = 0; i < num_bits; ++i) {
        result = (result << 1) | get_bit_at(key, bit_idx + i);
    }
    return result;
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

// --- Implementation 1: Array of Structures (AOS) ---
namespace aos {

struct Node {
    uint16_t data;
};

struct FTU {
    uint32_t magic;
    uint8_t nodes_used;
    ChildType root_node_type;
    uint8_t padding[2];
    Node nodes[FTU_NODE_CAPACITY];
};

template<int FANOUT_BITS>
class FractalTree {
    static_assert(FANOUT_BITS > 0 && FANOUT_BITS <= 5, "FANOUT_BITS must be between 1 and 5 due to FTU capacity.");
    static_assert(1 + BITMAP_SLOTS + (FANOUT * 2) < FTU_NODE_CAPACITY, "The fanout is too large to fit in a single FTU node");
    static constexpr int FANOUT = 1 << FANOUT_BITS;
    static constexpr int BITMAP_SLOTS = (FANOUT + 15) / 16;

    MmapArena arena;
    ArenaOffset root_ftu_offset;

    // --- Node Accessor Methods ---
    uint8_t get_test_bit_index(const FTU* ftu, uint8_t node_idx) const { return static_cast<uint8_t>((ftu->nodes[node_idx].data >> 9) & 0x7F); }
    uint8_t get_child_base_idx(const FTU* ftu, uint8_t node_idx) const { return static_cast<uint8_t>((ftu->nodes[node_idx].data >> 2) & 0x7F); }
    void set_instruction(FTU* ftu, uint8_t node_idx, uint8_t bit_index, uint8_t child_base_idx) {
        if (bit_index > MAX_BIT_INDEX || child_base_idx >= FTU_NODE_CAPACITY) throw std::out_of_range("Node instruction out of range");
        ftu->nodes[node_idx].data = (static_cast<uint16_t>(bit_index) << 9) | (static_cast<uint16_t>(child_base_idx) << 2);
    }

    NodeTypeBit get_child_type(const FTU* ftu, uint8_t child_base_idx, int child_idx) const {
        const Node* bitmap = &ftu->nodes[child_base_idx];
        const uint16_t& slot = bitmap[child_idx / 16].data;
        int bit_pos = child_idx % 16;
        return static_cast<NodeTypeBit>((slot >> bit_pos) & 1);
    }

    void set_child_type(FTU* ftu, uint8_t child_base_idx, int child_idx, NodeTypeBit type) {
        Node* bitmap = &ftu->nodes[child_base_idx];
        uint16_t& slot = bitmap[child_idx / 16].data;
        int bit_pos = child_idx % 16;
        if (type == NTB_INTERNAL) {
            slot |= (1 << bit_pos);
        } else {
            slot &= ~(1 << bit_pos);
        }
    }

    ArenaOffset get_offset_from_nodes(const Node* nodes, uint8_t index) const { return (static_cast<uint32_t>(nodes[index].data) << 16) | nodes[index + 1].data; }
    void set_offset_in_nodes(Node* nodes, uint8_t index, ArenaOffset offset) {
        nodes[index].data = static_cast<uint16_t>(offset >> 16);
        nodes[index + 1].data = static_cast<uint16_t>(offset & 0xFFFF);
    }

    ArenaOffset get_child_offset(const FTU* ftu, uint8_t child_base_idx, int child_idx) const {
        uint8_t ptr_array_base = child_base_idx + BITMAP_SLOTS;
        uint8_t child_offset_idx = ptr_array_base + (child_idx * 2);
        if (child_offset_idx >= FTU_NODE_CAPACITY -1) return 0;
        return get_offset_from_nodes(ftu->nodes, child_offset_idx);
    }

    void set_child_offset(FTU* ftu, uint8_t child_base_idx, int child_idx, ArenaOffset offset) {
        uint8_t ptr_array_base = child_base_idx + BITMAP_SLOTS;
        uint8_t child_offset_idx = ptr_array_base + (child_idx * 2);
        if (child_offset_idx >= FTU_NODE_CAPACITY -1) return;
        set_offset_in_nodes(ftu->nodes, child_offset_idx, offset);
    }
    // --- End Node Accessors ---

    ArenaOffset allocate_new_ftu() {
        ArenaOffset ftu_offset = arena.allocate(sizeof(FTU)); if (ftu_offset == 0) throw std::runtime_error("Arena out of memory for new FTU");
        FTU* ftu = arena.get<FTU>(ftu_offset);
        ftu->magic = FTU_MAGIC_NUMBER; ftu->nodes_used = 0; ftu->root_node_type = CT_UNUSED;
        memset(ftu->nodes, 0, sizeof(Node) * FTU_NODE_CAPACITY); return ftu_offset;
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
    size_t get_storage_used() const { return arena.get_used_space(); }
    std::string get_name() const { return "FractalTree (AOS, F" + std::to_string(FANOUT) + ")"; }

    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) return "";

        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;
        ArenaOffset current_offset = 0;

        while (true) {
            switch (current_type) {
                case CT_INTERNAL: {
                    uint8_t test_bit_idx = get_test_bit_index(ftu, node_idx);
                    int child_idx = get_bits_at(key, test_bit_idx, FANOUT_BITS);
                    uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);

                    current_offset = get_child_offset(ftu, child_base_idx, child_idx);
                    if (current_offset == 0) return ""; // Not found

                    NodeTypeBit child_type = get_child_type(ftu, child_base_idx, child_idx);

                    if (child_type == NTB_INTERNAL) {
                        node_idx = static_cast<uint8_t>(current_offset >> 16);
                    } else { // NTB_OFFSET
                        const FTU* target_ftu_header = arena.get<const FTU>(current_offset);
                        if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                            current_type = CT_JUMP;
                        } else {
                            current_type = CT_LEAF;
                        }
                    }
                    break;
                }
                case CT_JUMP: {
                    ftu = arena.get<FTU>(current_offset);
                    if (!ftu) return "";
                    current_type = ftu->root_node_type;
                    node_idx = 0;
                    break;
                }
                case CT_LEAF: {
                    const DataPayload* payload = arena.get<DataPayload>(current_offset);
                    if (!payload) return "";
                    std::string_view stored_key(payload->get_data(), payload->key_len);
                    if (key == stored_key) {
                        return std::string(payload->get_data() + payload->key_len, payload->val_len);
                    }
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
            set_offset_in_nodes(ftu->nodes, 0, data_offset);
            ftu->root_node_type = CT_LEAF;
            ftu->nodes_used = 2;
            return true;
        }

    restart_insertion:
        ftu = arena.get<FTU>(root_ftu_offset);

        FTU* parent_ftu = nullptr;
        uint8_t parent_node_idx = 0;
        int parent_child_idx = -1;

        uint8_t node_idx = 0;
        ChildType current_type = ftu->root_node_type;

        while (current_type == CT_INTERNAL) {
            uint8_t test_bit_idx = get_test_bit_index(ftu, node_idx);
            int child_idx = get_bits_at(key, test_bit_idx, FANOUT_BITS);
            uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);
            ArenaOffset offset = get_child_offset(ftu, child_base_idx, child_idx);

            if (offset == 0) {
                ArenaOffset new_data_offset = allocate_data_payload(key, value);
                set_child_offset(ftu, child_base_idx, child_idx, new_data_offset);
                set_child_type(ftu, child_base_idx, child_idx, NTB_OFFSET);
                return true;
            }

            parent_ftu = ftu;
            parent_node_idx = node_idx;
            parent_child_idx = child_idx;

            NodeTypeBit child_type = get_child_type(ftu, child_base_idx, child_idx);
            if (child_type == NTB_INTERNAL) {
                node_idx = static_cast<uint8_t>(offset >> 16);
                continue;
            }

            const FTU* target_ftu_header = arena.get<const FTU>(offset);
            if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                 ftu = const_cast<FTU*>(target_ftu_header);
                 current_type = ftu->root_node_type;
                 node_idx = 0;
                 parent_ftu = nullptr;
            } else {
                current_type = CT_LEAF;
            }
        }

        if (current_type == CT_LEAF) {
            ArenaOffset leaf_offset;
            if (parent_ftu) {
                leaf_offset = get_child_offset(parent_ftu, get_child_base_idx(parent_ftu, parent_node_idx), parent_child_idx);
            } else {
                leaf_offset = get_offset_from_nodes(ftu->nodes, 0);
            }

            const DataPayload* payload = arena.get<DataPayload>(leaf_offset);
            if (!payload) return false;
            std::string_view existing_key(payload->get_data(), payload->key_len);
            if (existing_key == key) return false;

            int crit_bit = find_first_differing_bit(key, existing_key);
            if (crit_bit == -1 || crit_bit / 8 >= 16) return false;

            FTU* ftu_to_modify = parent_ftu ? parent_ftu : ftu;
            const int space_needed = 1 + BITMAP_SLOTS + (FANOUT * 2);
            if (ftu_to_modify->nodes_used + space_needed > FTU_NODE_CAPACITY) {
                ArenaOffset new_ftu_offset = allocate_new_ftu();
                FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                set_offset_in_nodes(new_ftu->nodes, 0, leaf_offset);
                new_ftu->root_node_type = CT_LEAF;
                new_ftu->nodes_used = 2;

                if (parent_ftu) {
                    uint8_t p_child_base_idx = get_child_base_idx(parent_ftu, parent_node_idx);
                    set_child_offset(parent_ftu, p_child_base_idx, parent_child_idx, new_ftu_offset);
                } else {
                    ftu_to_modify->root_node_type = CT_JUMP;
                    set_offset_in_nodes(ftu_to_modify->nodes, 0, new_ftu_offset);
                }
                goto restart_insertion;
            }

            uint8_t new_internal_node_idx = (parent_ftu) ? ftu_to_modify->nodes_used++ : 0;

            uint8_t new_child_base_idx = ftu_to_modify->nodes_used;
            ftu_to_modify->nodes_used += (BITMAP_SLOTS + FANOUT * 2);

            set_instruction(ftu_to_modify, new_internal_node_idx, crit_bit, new_child_base_idx);
            memset(&ftu_to_modify->nodes[new_child_base_idx], 0, (BITMAP_SLOTS + FANOUT * 2) * sizeof(Node));

            ArenaOffset new_data_offset = allocate_data_payload(key, value);
            int new_key_child_idx = get_bits_at(key, crit_bit, FANOUT_BITS);
            int old_key_child_idx = get_bits_at(existing_key, crit_bit, FANOUT_BITS);

            set_child_offset(ftu_to_modify, new_child_base_idx, new_key_child_idx, new_data_offset);
            set_child_type(ftu_to_modify, new_child_base_idx, new_key_child_idx, NTB_OFFSET);

            set_child_offset(ftu_to_modify, new_child_base_idx, old_key_child_idx, leaf_offset);
            set_child_type(ftu_to_modify, new_child_base_idx, old_key_child_idx, NTB_OFFSET);

            if (parent_ftu) {
                uint8_t p_child_base_idx = get_child_base_idx(parent_ftu, parent_node_idx);
                set_child_type(parent_ftu, p_child_base_idx, parent_child_idx, NTB_INTERNAL);
                set_child_offset(parent_ftu, p_child_base_idx, parent_child_idx, (ArenaOffset)new_internal_node_idx << 16);
            } else {
                ftu_to_modify->root_node_type = CT_INTERNAL;
                if (new_internal_node_idx != 0) {
                    ftu_to_modify->nodes[0] = ftu_to_modify->nodes[new_internal_node_idx];
                    ftu_to_modify->nodes[new_internal_node_idx].data = 0;
                    ftu_to_modify->nodes_used--;
                }
            }
            return true;
        }
        return false;
    }
};
} // namespace aos

// --- Implementation 2: Structure of Arrays (SOA) ---
namespace soa {
struct FTU {
    uint32_t magic;
    uint8_t nodes_used;
    ChildType root_node_type;
    uint8_t padding[2];
    uint16_t node_data[FTU_NODE_CAPACITY];
};

template<int FANOUT_BITS>
class FractalTree {
    static_assert(FANOUT_BITS > 0 && FANOUT_BITS <= 5, "FANOUT_BITS must be between 1 and 5 due to FTU capacity.");
    static_assert(1 + BITMAP_SLOTS + (FANOUT * 2) < FTU_NODE_CAPACITY, "The fanout is too large to fit in a single FTU node");
    static constexpr int FANOUT = 1 << FANOUT_BITS;
    static constexpr int BITMAP_SLOTS = (FANOUT + 15) / 16;

    MmapArena arena;
    ArenaOffset root_ftu_offset;

    // --- Node Accessor Methods ---
    uint8_t get_test_bit_index(const FTU* ftu, uint8_t node_idx) const { return static_cast<uint8_t>((ftu->node_data[node_idx] >> 9) & 0x7F); }
    uint8_t get_child_base_idx(const FTU* ftu, uint8_t node_idx) const { return static_cast<uint8_t>((ftu->node_data[node_idx] >> 2) & 0x7F); }
    void set_instruction(FTU* ftu, uint8_t node_idx, uint8_t bit_index, uint8_t child_base_idx) {
        if (bit_index > MAX_BIT_INDEX || child_base_idx >= FTU_NODE_CAPACITY) throw std::out_of_range("Node instruction out of range");
        ftu->node_data[node_idx] = (static_cast<uint16_t>(bit_index) << 9) | (static_cast<uint16_t>(child_base_idx) << 2);
    }

    NodeTypeBit get_child_type(const FTU* ftu, uint8_t child_base_idx, int child_idx) const {
        const uint16_t* bitmap = &ftu->node_data[child_base_idx];
        const uint16_t& slot = bitmap[child_idx / 16];
        int bit_pos = child_idx % 16;
        return static_cast<NodeTypeBit>((slot >> bit_pos) & 1);
    }

    void set_child_type(FTU* ftu, uint8_t child_base_idx, int child_idx, NodeTypeBit type) {
        uint16_t* bitmap = &ftu->node_data[child_base_idx];
        uint16_t& slot = bitmap[child_idx / 16];
        int bit_pos = child_idx % 16;
        if (type == NTB_INTERNAL) {
            slot |= (1 << bit_pos);
        } else {
            slot &= ~(1 << bit_pos);
        }
    }

    ArenaOffset get_child_offset(const FTU* ftu, uint8_t child_base_idx, int child_idx) const {
        uint8_t ptr_array_base = child_base_idx + BITMAP_SLOTS;
        uint8_t child_offset_idx = ptr_array_base + (child_idx * 2);
        if (child_offset_idx >= FTU_NODE_CAPACITY -1) return 0; // Out of bounds
        return get_offset_from_nodes(ftu, child_offset_idx);
    }

    void set_child_offset(FTU* ftu, uint8_t child_base_idx, int child_idx, ArenaOffset offset) {
        uint8_t ptr_array_base = child_base_idx + BITMAP_SLOTS;
        uint8_t child_offset_idx = ptr_array_base + (child_idx * 2);
        if (child_offset_idx >= FTU_NODE_CAPACITY -1) return; // Out of bounds
        set_offset_in_nodes(ftu, child_offset_idx, offset);
    }

    ArenaOffset get_offset_from_nodes(const FTU* ftu, uint8_t index) const { return (static_cast<uint32_t>(ftu->node_data[index]) << 16) | ftu->node_data[index + 1]; }
    void set_offset_in_nodes(FTU* ftu, uint8_t index, ArenaOffset offset) {
        ftu->node_data[index] = static_cast<uint16_t>(offset >> 16);
        ftu->node_data[index + 1] = static_cast<uint16_t>(offset & 0xFFFF);
    }
    // --- End Node Accessors ---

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
    size_t get_storage_used() const { return arena.get_used_space(); }
    std::string get_name() const {
        return "FractalTree (SOA, F" + std::to_string(FANOUT) + ")";
    }
    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) return "";

        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;
        ArenaOffset current_offset = 0;

        while (true) {
            switch (current_type) {
                case CT_INTERNAL: {
                    uint8_t test_bit_idx = get_test_bit_index(ftu, node_idx);
                    int child_idx = get_bits_at(key, test_bit_idx, FANOUT_BITS);
                    uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);

                    current_offset = get_child_offset(ftu, child_base_idx, child_idx);
                    if (current_offset == 0) return ""; // Not found

                    NodeTypeBit child_type = get_child_type(ftu, child_base_idx, child_idx);

                    if (child_type == NTB_INTERNAL) {
                        node_idx = static_cast<uint8_t>(current_offset >> 16);
                    } else { // NTB_OFFSET
                        const FTU* target_ftu_header = arena.get<const FTU>(current_offset);
                        if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                            current_type = CT_JUMP;
                        } else {
                            current_type = CT_LEAF;
                        }
                    }
                    break;
                }
                case CT_JUMP: {
                    ftu = arena.get<FTU>(current_offset);
                    if (!ftu) return "";
                    current_type = ftu->root_node_type;
                    node_idx = 0;
                    break;
                }
                case CT_LEAF: {
                    const DataPayload* payload = arena.get<DataPayload>(current_offset);
                    if (!payload) return "";
                    std::string_view stored_key(payload->get_data(), payload->key_len);
                    if (key == stored_key) {
                        return std::string(payload->get_data() + payload->key_len, payload->val_len);
                    }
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
            ftu->root_node_type = CT_LEAF;
            ftu->nodes_used = 2;
            return true;
        }

    restart_insertion:
        ftu = arena.get<FTU>(root_ftu_offset);

        FTU* parent_ftu = nullptr;
        uint8_t parent_node_idx = 0;
        int parent_child_idx = -1;

        uint8_t node_idx = 0;
        ChildType current_type = ftu->root_node_type;

        // --- Traversal Phase ---
        while (current_type == CT_INTERNAL) {
            uint8_t test_bit_idx = get_test_bit_index(ftu, node_idx);
            int child_idx = get_bits_at(key, test_bit_idx, FANOUT_BITS);
            uint8_t child_base_idx = get_child_base_idx(ftu, node_idx);
            ArenaOffset offset = get_child_offset(ftu, child_base_idx, child_idx);

            if (offset == 0) { // Found an empty slot. Insert here.
                ArenaOffset new_data_offset = allocate_data_payload(key, value);
                set_child_offset(ftu, child_base_idx, child_idx, new_data_offset);
                set_child_type(ftu, child_base_idx, child_idx, NTB_OFFSET);
                return true;
            }

            parent_ftu = ftu;
            parent_node_idx = node_idx;
            parent_child_idx = child_idx;

            NodeTypeBit child_type = get_child_type(ftu, child_base_idx, child_idx);
            if (child_type == NTB_INTERNAL) {
                node_idx = static_cast<uint8_t>(offset >> 16);
                continue; // Continue traversal in same FTU
            }

            // Child is an offset, check for jump or break to handle leaf
            const FTU* target_ftu_header = arena.get<const FTU>(offset);
            if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                 ftu = const_cast<FTU*>(target_ftu_header);
                 current_type = ftu->root_node_type;
                 node_idx = 0;
                 parent_ftu = nullptr; // We are now in a new FTU, parent is not tracked.
            } else {
                current_type = CT_LEAF; // It's a leaf, break to handle split
            }
        }

        // --- Action Phase (if we didn't return from an empty slot) ---
        if (current_type == CT_LEAF) {
            ArenaOffset leaf_offset;
            if (parent_ftu) {
                leaf_offset = get_child_offset(parent_ftu, get_child_base_idx(parent_ftu, parent_node_idx), parent_child_idx);
            } else { // This leaf is the root of the current FTU
                leaf_offset = get_offset_from_nodes(ftu, 0);
            }

            const DataPayload* payload = arena.get<DataPayload>(leaf_offset);
            if (!payload) return false;
            std::string_view existing_key(payload->get_data(), payload->key_len);
            if (existing_key == key) return false;

            int crit_bit = find_first_differing_bit(key, existing_key);
            if (crit_bit == -1 || crit_bit / 8 >= 16) return false;

            FTU* ftu_to_modify = parent_ftu ? parent_ftu : ftu;
            const int space_needed = 1 + BITMAP_SLOTS + (FANOUT * 2);
            if (ftu_to_modify->nodes_used + space_needed > FTU_NODE_CAPACITY) {
                ArenaOffset new_ftu_offset = allocate_new_ftu();
                FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                set_offset_in_nodes(new_ftu, 0, leaf_offset);
                new_ftu->root_node_type = CT_LEAF;
                new_ftu->nodes_used = 2;

                if (parent_ftu) {
                    uint8_t p_child_base_idx = get_child_base_idx(parent_ftu, parent_node_idx);
                    set_child_offset(parent_ftu, p_child_base_idx, parent_child_idx, new_ftu_offset);
                } else { // The root of ftu_to_modify was the leaf, now it becomes a jump
                    ftu_to_modify->root_node_type = CT_JUMP;
                    set_offset_in_nodes(ftu_to_modify, 0, new_ftu_offset);
                }
                goto restart_insertion;
            }

            // Space is available, create the new internal node.
            uint8_t new_internal_node_idx;
            if (parent_ftu) {
                new_internal_node_idx = ftu_to_modify->nodes_used++;
            } else { // Repurposing the root node's location for the new internal node
                new_internal_node_idx = 0;
            }

            uint8_t new_child_base_idx = ftu_to_modify->nodes_used;
            ftu_to_modify->nodes_used += (BITMAP_SLOTS + FANOUT * 2);

            set_instruction(ftu_to_modify, new_internal_node_idx, crit_bit, new_child_base_idx);
            memset(&ftu_to_modify->node_data[new_child_base_idx], 0, (BITMAP_SLOTS + FANOUT * 2) * sizeof(uint16_t));

            ArenaOffset new_data_offset = allocate_data_payload(key, value);
            int new_key_child_idx = get_bits_at(key, crit_bit, FANOUT_BITS);
            int old_key_child_idx = get_bits_at(existing_key, crit_bit, FANOUT_BITS);

            set_child_offset(ftu_to_modify, new_child_base_idx, new_key_child_idx, new_data_offset);
            set_child_type(ftu_to_modify, new_child_base_idx, new_key_child_idx, NTB_OFFSET);

            set_child_offset(ftu_to_modify, new_child_base_idx, old_key_child_idx, leaf_offset);
            set_child_type(ftu_to_modify, new_child_base_idx, old_key_child_idx, NTB_OFFSET);

            if (parent_ftu) {
                uint8_t p_child_base_idx = get_child_base_idx(parent_ftu, parent_node_idx);
                set_child_type(parent_ftu, p_child_base_idx, parent_child_idx, NTB_INTERNAL);
                set_child_offset(parent_ftu, p_child_base_idx, parent_child_idx, (ArenaOffset)new_internal_node_idx << 16);
            } else {
                ftu_to_modify->root_node_type = CT_INTERNAL;
                // If we repurposed the root, the instruction is already at node_idx 0.
                if (new_internal_node_idx != 0) {
                    // This case should be impossible with the new logic, but as a safeguard:
                    ftu_to_modify->node_data[0] = ftu_to_modify->node_data[new_internal_node_idx];
                    ftu_to_modify->node_data[new_internal_node_idx] = 0;
                    ftu_to_modify->nodes_used--; // Reclaim the slot
                }
            }
            return true;
        }
        return false;
    }
};
} // namespace soa

// --- Implementation 3: Paged Arena ---
// (This implementation was abandoned due to a persistent and unresolvable bug.)

const size_t BENCH_ARENA_SIZE_MB = 256;
const int BENCH_ITEM_COUNT = 1000000;
template<typename TreeType>
void run_fractal_tree_benchmark(const std::string& mmap_file_prefix, size_t arena_size_mb) {
    std::string tree_name;
    const std::string seq_mmap_file = mmap_file_prefix + "_sequential.mmap";
    {
        TreeType seq_tree(seq_mmap_file, arena_size_mb);
        tree_name = seq_tree.get_name();
        std::cout << "--- " << tree_name << " Benchmark ---" << std::endl;
        std::cout << "Items: " << BENCH_ITEM_COUNT << ", Arena: " << arena_size_mb << " MB" << std::endl;
        std::vector<std::string> seq_keys;
        seq_keys.reserve(BENCH_ITEM_COUNT);
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) { char key_buf[17]; snprintf(key_buf, sizeof(key_buf), "key-%08d", i); seq_keys.push_back(key_buf); }
        seq_tree.advise_memory_usage(MADV_SEQUENTIAL);
        auto start = std::chrono::high_resolution_clock::now();
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) { seq_tree.insert(seq_keys[i], "v"); }
        auto end = std::chrono::high_resolution_clock::now();
        auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
        long long avg_insert_ns = BENCH_ITEM_COUNT > 0 ? duration.count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Sequential] Insertions: " << std::setw(5) << avg_insert_ns << " ns/op. "
                  << "(Storage: " << std::setw(9) << seq_tree.get_storage_used() << " bytes)" << std::endl;
        seq_tree.advise_memory_usage(MADV_RANDOM);
        long long successful_finds = 0;
        start = std::chrono::high_resolution_clock::now();
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) { if (seq_tree.find(seq_keys[i]) == "v") { successful_finds++; } }
        end = std::chrono::high_resolution_clock::now();
        duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
        long long avg_get_ns = BENCH_ITEM_COUNT > 0 ? duration.count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Sequential] Gets:         " << std::setw(5) << avg_get_ns << " ns/op." << std::endl;
        if (successful_finds != BENCH_ITEM_COUNT) { throw std::runtime_error(tree_name + " sequential verification failed! Found " + std::to_string(successful_finds) + " keys, expected " + std::to_string(BENCH_ITEM_COUNT)); }
    }
    const std::string rand_mmap_file = mmap_file_prefix + "_random.mmap";
    {
        TreeType rand_tree(rand_mmap_file, arena_size_mb);
        std::vector<std::string> rand_keys;
        rand_keys.reserve(BENCH_ITEM_COUNT);
        std::mt19937_64 rng(std::random_device{}());
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) {
            uint64_t r1 = rng(); uint64_t r2 = rng(); std::string rkey(16, ' ');
            memcpy(&rkey[0], &r1, 8); memcpy(&rkey[8], &r2, 8); rand_keys.push_back(rkey);
        }
        rand_tree.advise_memory_usage(MADV_SEQUENTIAL);
        auto start = std::chrono::high_resolution_clock::now();
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) { rand_tree.insert(rand_keys[i], "v"); }
        auto end = std::chrono::high_resolution_clock::now();
        auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
        long long avg_insert_ns = BENCH_ITEM_COUNT > 0 ? duration.count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Random]     Insertions: " << std::setw(5) << avg_insert_ns << " ns/op. "
                  << "(Storage: " << std::setw(9) << rand_tree.get_storage_used() << " bytes)" << std::endl;
        rand_tree.advise_memory_usage(MADV_RANDOM);
        long long successful_finds = 0;
        start = std::chrono::high_resolution_clock::now();
        std::shuffle(rand_keys.begin(), rand_keys.end(), rng);
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) { if (rand_tree.find(rand_keys[i]) == "v") { successful_finds++; } }
        end = std::chrono::high_resolution_clock::now();
        duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
        long long avg_get_ns = BENCH_ITEM_COUNT > 0 ? duration.count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Random]     Gets:         " << std::setw(5) << avg_get_ns << " ns/op." << std::endl;
        if (successful_finds != BENCH_ITEM_COUNT) { throw std::runtime_error(tree_name + " random verification failed! Found " + std::to_string(successful_finds) + " keys, expected " + std::to_string(BENCH_ITEM_COUNT)); }
    }
}
template<typename ContainerType>
void run_std_container_benchmark(const std::string& container_name) {
    std::cout << "--- " << container_name << " Benchmark ---" << std::endl;
    std::cout << "Items: " << BENCH_ITEM_COUNT << std::endl;
    {
        ContainerType c; std::vector<std::string> keys; keys.reserve(BENCH_ITEM_COUNT);
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) { char k[17]; snprintf(k, sizeof(k), "key-%08d", i); keys.push_back(k); }
        auto s = std::chrono::high_resolution_clock::now();
        for (const auto& k : keys) { c.insert({k, "v"}); }
        auto e = std::chrono::high_resolution_clock::now();
        long long avg_i = BENCH_ITEM_COUNT > 0 ? std::chrono::duration_cast<std::chrono::nanoseconds>(e - s).count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Sequential] Insertions: " << std::setw(5) << avg_i << " ns/op." << std::endl;
        long long finds = 0;
        s = std::chrono::high_resolution_clock::now();
        for (const auto& k : keys) { if (c.find(k) != c.end()) { finds++; } }
        e = std::chrono::high_resolution_clock::now();
        long long avg_g = BENCH_ITEM_COUNT > 0 ? std::chrono::duration_cast<std::chrono::nanoseconds>(e - s).count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Sequential] Gets:         " << std::setw(5) << avg_g << " ns/op." << std::endl;
        if (finds != BENCH_ITEM_COUNT) { throw std::runtime_error(container_name + " sequential verification failed!"); }
    }
    {
        ContainerType c; std::vector<std::string> keys; keys.reserve(BENCH_ITEM_COUNT);
        std::mt19937_64 rng(std::random_device{}());
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) { uint64_t r1 = rng(), r2 = rng(); std::string k(16, ' '); memcpy(&k[0], &r1, 8); memcpy(&k[8], &r2, 8); keys.push_back(k); }
        auto s = std::chrono::high_resolution_clock::now();
        for (const auto& k : keys) { c.insert({k, "v"}); }
        auto e = std::chrono::high_resolution_clock::now();
        long long avg_i = BENCH_ITEM_COUNT > 0 ? std::chrono::duration_cast<std::chrono::nanoseconds>(e - s).count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Random]     Insertions: " << std::setw(5) << avg_i << " ns/op." << std::endl;
        long long finds = 0;
        std::shuffle(keys.begin(), keys.end(), rng);
        s = std::chrono::high_resolution_clock::now();
        for (const auto& k : keys) { if (c.find(k) != c.end()) { finds++; } }
        e = std::chrono::high_resolution_clock::now();
        long long avg_g = BENCH_ITEM_COUNT > 0 ? std::chrono::duration_cast<std::chrono::nanoseconds>(e - s).count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Random]     Gets:         " << std::setw(5) << avg_g << " ns/op." << std::endl;
        if (finds != BENCH_ITEM_COUNT) { throw std::runtime_error(container_name + " random verification failed!"); }
    }
}

int main() {
    try {
        std::cout << "NOTE: Fanout 64 is not supported with the current node design due to capacity limits." << std::endl;
        std::cout << "Running benchmarks for fanouts 2, 4, 8, 16, 32.\n" << std::endl;

        run_fractal_tree_benchmark<aos::FractalTree<1>>("aos_tree_f2", BENCH_ARENA_SIZE_MB);
        run_fractal_tree_benchmark<soa::FractalTree<1>>("soa_tree_f2", BENCH_ARENA_SIZE_MB);
        std::cout << "\n" << std::string(80, '-') << "\n" << std::endl;

        run_fractal_tree_benchmark<aos::FractalTree<2>>("aos_tree_f4", BENCH_ARENA_SIZE_MB);
        run_fractal_tree_benchmark<soa::FractalTree<2>>("soa_tree_f4", BENCH_ARENA_SIZE_MB);
        std::cout << "\n" << std::string(80, '-') << "\n" << std::endl;

        run_fractal_tree_benchmark<aos::FractalTree<3>>("aos_tree_f8", BENCH_ARENA_SIZE_MB);
        run_fractal_tree_benchmark<soa::FractalTree<3>>("soa_tree_f8", BENCH_ARENA_SIZE_MB);
        std::cout << "\n" << std::string(80, '-') << "\n" << std::endl;

        run_fractal_tree_benchmark<aos::FractalTree<4>>("aos_tree_f16", BENCH_ARENA_SIZE_MB);
        run_fractal_tree_benchmark<soa::FractalTree<4>>("soa_tree_f16", BENCH_ARENA_SIZE_MB);
        std::cout << "\n" << std::string(80, '-') << "\n" << std::endl;

        run_fractal_tree_benchmark<aos::FractalTree<5>>("aos_tree_f32", BENCH_ARENA_SIZE_MB);
        run_fractal_tree_benchmark<soa::FractalTree<5>>("soa_tree_f32", BENCH_ARENA_SIZE_MB);

        std::cout << "\n" << std::string(80, '=') << "\n" << std::endl;
        run_std_container_benchmark<std::unordered_map<std::string, std::string>>("std::unordered_map");
        std::cout << "\n" << std::string(80, '=') << "\n" << std::endl;
        run_std_container_benchmark<std::map<std::string, std::string>>("std::map");
    } catch (const std::exception& e) {
        std::cerr << "\n\n*** An error occurred: " << e.what() << " ***" << std::endl;
        return 1;
    }
    return 0;
}
