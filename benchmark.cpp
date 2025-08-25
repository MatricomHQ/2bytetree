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
using ArenaOffset = uint64_t; // Changed to 64-bit for SRF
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
        // if (capacity > std::numeric_limits<uint32_t>::max()) { throw std::invalid_argument("Arena size cannot exceed 4GB (32-bit offset limit)"); }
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
    size_t get_used_memory() const { return used.load(std::memory_order_relaxed); }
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


// --- Implementation SRF: Sequential Radix Forest (AOS) ---
namespace srf {

// A Node is exactly 8 bytes. It can be an internal node or an offset node.
enum class NodeType : uint8_t { Internal, Offset };
union Node {
    // Internal Node for a crit-bit tree.
    struct {
        uint32_t bit_index;     // The bit to test (0-based from start of key).
        uint8_t left_idx;       // Index of the left child node in the FTU.
        uint8_t right_idx;      // Index of the right child node in the FTU.
        NodeType left_type;     // Type of the left child.
        NodeType right_type;    // Type of the right child.
    } internal;

    // Offset Node (for Leaf or Jump pointers).
    // The top 2 bits of the offset are used as tags.
    // 10xxxx... = Leaf (points to DataPayload)
    // 11xxxx... = Jump (points to another FTU)
    ArenaOffset offset;
};
static_assert(sizeof(Node) == 8, "Node size must be 8 bytes");

// Helper functions for tagged offsets
inline bool is_offset_node(const Node* n) { return (n->offset >> 63) == 1; }
inline bool is_jump_node(const Node* n) { return ((n->offset >> 62) & 0b11) == 0b11; }
inline bool is_leaf_node(const Node* n) { return ((n->offset >> 62) & 0b11) == 0b10; }
inline ArenaOffset get_offset(const Node* n) { return n->offset & 0x3FFFFFFFFFFFFFFF; }
inline void set_leaf_offset(Node* n, ArenaOffset off) { n->offset = (1ULL << 63) | (0ULL << 62) | off; }
inline void set_jump_offset(Node* n, ArenaOffset off) { n->offset = (1ULL << 63) | (1ULL << 62) | off; }

// A Fractal Tree Unit is a 2048-byte page.
// It contains a small header and a flat array of nodes.
struct FTU {
    uint8_t nodes_used;  // Local bump allocator for nodes in this FTU (0-254).
    uint8_t reserved[7]; // Padding to align nodes to 8 bytes.
    Node nodes[255];     // 255 nodes * 8 bytes/node = 2040 bytes.
};
static_assert(sizeof(FTU) == 2048, "FTU size must be 2048 bytes");

} // namespace srf
namespace srf {
class FractalTree {
    MmapArena arena;
    ArenaOffset root_ftu_offset;

    ArenaOffset allocate_new_ftu() {
        ArenaOffset ftu_offset = arena.allocate(sizeof(FTU));
        if (ftu_offset == 0) {
            throw std::runtime_error("Arena out of memory for new FTU");
        }
        FTU* ftu = arena.get<FTU>(ftu_offset);
        ftu->nodes_used = 0;
        // All nodes are implicitly zeroed by the OS via mmap.
        return ftu_offset;
    }

    ArenaOffset allocate_data_payload(std::string_view key, std::string_view value) {
        size_t total_size = sizeof(DataPayload) + key.length() + value.length();
        ArenaOffset offset = arena.allocate(total_size);
        if (offset == 0) {
            throw std::runtime_error("Arena out of memory for data payload");
        }
        DataPayload* payload = arena.get<DataPayload>(offset);
        payload->key_len = static_cast<uint32_t>(key.length());
        payload->val_len = static_cast<uint32_t>(value.length());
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
    size_t get_used_memory() const { return arena.get_used_memory(); }
    std::string get_name() const { return "FractalTree (SRF)"; }

    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->nodes_used == 0) return "";
        const Node* node = &ftu->nodes[0];
        while (true) {
            if (is_leaf_node(node)) {
                const DataPayload* payload = arena.get<DataPayload>(get_offset(node));
                if (!payload) return "";
                std::string_view stored_key(payload->get_data(), payload->key_len);
                return (key == stored_key) ? std::string(payload->get_data() + payload->key_len, payload->val_len) : "";
            }
            if (is_jump_node(node)) {
                ftu = arena.get<FTU>(get_offset(node));
                if (!ftu) return "";
                node = &ftu->nodes[0];
                continue;
            }
            int bit = get_bit_at(key, node->internal.bit_index);
            NodeType child_type;
            if (bit == 0) {
                child_type = node->internal.left_type;
                node = &ftu->nodes[node->internal.left_idx];
            } else {
                child_type = node->internal.right_type;
                node = &ftu->nodes[node->internal.right_idx];
            }
            if (child_type == NodeType::Internal) continue;
        }
    }

    bool insert(std::string_view key, std::string_view value) {
    restart_insertion:
        FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->nodes_used == 0) {
            ArenaOffset data_offset = allocate_data_payload(key, value);
            set_leaf_offset(&ftu->nodes[0], data_offset);
            ftu->nodes_used = 1;
            return true;
        }

        Node* node = &ftu->nodes[0];
        Node* parent = nullptr;
        bool is_left_child = false;

        while (true) {
            if (is_leaf_node(node)) {
                Node old_leaf_data = *node; // Make a copy of the leaf before overwriting
                const DataPayload* payload = arena.get<DataPayload>(get_offset(&old_leaf_data));
                std::string_view existing_key(payload->get_data(), payload->key_len);
                if (existing_key == key) return false;

                int crit_bit = find_first_differing_bit(key, existing_key);
                if (crit_bit == -1) return false;

                if (ftu->nodes_used + 2 > 255) {
                    ArenaOffset new_ftu_offset = allocate_new_ftu();
                    FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                    new_ftu->nodes[0] = old_leaf_data; // Move original leaf to new FTU
                    new_ftu->nodes_used = 1;
                    set_jump_offset(node, new_ftu_offset);
                    goto restart_insertion;
                }

                Node* internal_node = node; // The leaf node becomes an internal node

                uint8_t old_leaf_idx = ftu->nodes_used++;
                ftu->nodes[old_leaf_idx] = old_leaf_data;

                uint8_t new_leaf_idx = ftu->nodes_used++;
                Node* new_leaf_node = &ftu->nodes[new_leaf_idx];
                ArenaOffset new_data_offset = allocate_data_payload(key, value);
                set_leaf_offset(new_leaf_node, new_data_offset);

                int bit = get_bit_at(key, crit_bit);
                internal_node->internal.bit_index = crit_bit;
                if (bit == 0) {
                    internal_node->internal.left_idx = new_leaf_idx;
                    internal_node->internal.left_type = NodeType::Offset;
                    internal_node->internal.right_idx = old_leaf_idx;
                    internal_node->internal.right_type = NodeType::Offset;
                } else {
                    internal_node->internal.left_idx = old_leaf_idx;
                    internal_node->internal.left_type = NodeType::Offset;
                    internal_node->internal.right_idx = new_leaf_idx;
                    internal_node->internal.right_type = NodeType::Offset;
                }

                if (parent) {
                    if (is_left_child) parent->internal.left_type = NodeType::Internal;
                    else parent->internal.right_type = NodeType::Internal;
                }
                return true;
            }

            if (is_jump_node(node)) {
                ftu = arena.get<FTU>(get_offset(node));
                node = &ftu->nodes[0];
                parent = nullptr;
                continue;
            }

            parent = node;
            int bit = get_bit_at(key, node->internal.bit_index);
            NodeType child_type;
            if (bit == 0) {
                is_left_child = true;
                child_type = node->internal.left_type;
                node = &ftu->nodes[node->internal.left_idx];
            } else {
                is_left_child = false;
                child_type = node->internal.right_type;
                node = &ftu->nodes[node->internal.right_idx];
            }
            if (child_type == NodeType::Internal) continue;
        }
    }
};
} // namespace srf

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
                  << "Arena Used: " << std::fixed << std::setprecision(2) << (seq_tree.get_used_memory() / (1024.0*1024.0)) << " MB" << std::endl;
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
                  << "Arena Used: " << std::fixed << std::setprecision(2) << (rand_tree.get_used_memory() / (1024.0*1024.0)) << " MB" << std::endl;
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
        run_fractal_tree_benchmark<srf::FractalTree>("srf_tree", BENCH_ARENA_SIZE_MB);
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
