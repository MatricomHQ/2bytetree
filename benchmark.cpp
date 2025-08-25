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
#ifndef MADV_SEQUENTIAL
#define MADV_SEQUENTIAL 2
#endif
#ifndef MADV_RANDOM
#define MADV_RANDOM 4
#endif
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
    size_t get_used() const { return used.load(std::memory_order_relaxed); }
};

inline int get_bit_at(std::string_view key, int bit_idx) {
    int byte_idx = bit_idx >> 3;
    int bit_in_byte = 7 - (bit_idx & 7);
    if (byte_idx >= key.length()) return 0;
    return (key[byte_idx] >> bit_in_byte) & 1;
}

inline int get_bits_at(std::string_view key, int bit_idx, int num_bits) {
    if (num_bits == 0) return 0;
    int result = 0;
    for (int i = 0; i < num_bits; ++i) {
        int current_bit_idx = bit_idx + i;
        int current_byte_idx = current_bit_idx >> 3;
        int bit;
        if (current_byte_idx >= key.length()) {
            bit = 0;
        } else {
            int current_bit_in_byte = 7 - (current_bit_idx & 7);
            bit = (key[current_byte_idx] >> current_bit_in_byte) & 1;
        }
        result = (result << 1) | bit;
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

// --- Data Structures for Fractal Tree ---

// Represents an internal node within an FTU's buffer.
// It contains the bit index to test and an array of child pointers.
// This struct is not stored directly, but is a layout for data in the buffer.
template<int Fanout>
struct InternalNode {
    uint32_t test_bit_index;
    uint32_t children[Fanout];
};

constexpr size_t FTU_BUFFER_SIZE = 4096 - 16; // Make FTU roughly page-aligned
struct FTU {
    uint32_t magic;
    uint32_t nodes_used; // Now in bytes, relative to the start of buffer
    uint32_t root_node_offset; // Offset within this FTU's buffer to the root node
    uint8_t padding[4];
    alignas(8) uint8_t buffer[FTU_BUFFER_SIZE];
};

template<int FanoutPower>
class FractalTree {
    static constexpr int Fanout = 1 << FanoutPower;
    static constexpr int FanoutPowerBits = FanoutPower;

    // Child Pointer Tagging
    // A child pointer is a uint32_t. The top 2 bits are the tag.
    // 00: Empty
    // 01: Leaf (Arena offset to DataPayload)
    // 10: Internal (FTU buffer offset to an internal node)
    // 11: Jump (Arena offset to another FTU)
    static constexpr uint32_t TAG_MASK = 0xC0000000;
    static constexpr uint32_t PTR_MASK = 0x3FFFFFFF;
    static constexpr uint32_t TAG_EMPTY = 0x00000000;
    static constexpr uint32_t TAG_LEAF = 0x40000000;
    static constexpr uint32_t TAG_INTERNAL = 0x80000000;
    static constexpr uint32_t TAG_JUMP = 0xC0000000;

    MmapArena arena; ArenaOffset root_ftu_offset;
    ArenaOffset allocate_new_ftu() {
        ArenaOffset ftu_offset = arena.allocate(sizeof(FTU)); if (ftu_offset == 0) throw std::runtime_error("Arena out of memory for new FTU");
        FTU* ftu = arena.get<FTU>(ftu_offset);
        ftu->magic = FTU_MAGIC_NUMBER;
        ftu->nodes_used = 0;
        ftu->root_node_offset = TAG_EMPTY;
        return ftu_offset;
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
    std::string get_name() const {
        return "FractalTree (Fanout " + std::to_string(Fanout) + ")";
    }
    size_t get_storage_used() const { return arena.get_used(); }
    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (!ftu) return "";

        uint32_t current_ptr = ftu->root_node_offset;

        while (true) {
            uint32_t tag = current_ptr & TAG_MASK;
            uint32_t value = current_ptr & PTR_MASK;

            switch (tag) {
                case TAG_EMPTY:
                    return "";

                case TAG_LEAF: {
                    const DataPayload* payload = arena.get<DataPayload>(value);
                    if (!payload) return ""; // Should not happen
                    std::string_view stored_key(payload->get_data(), payload->key_len);
                    if (key == stored_key) {
                        return std::string(payload->get_data() + payload->key_len, payload->val_len);
                    }
                    return "";
                }

                case TAG_INTERNAL: {
                    const auto* node = reinterpret_cast<const InternalNode<Fanout>*>(ftu->buffer + value);
                    int chunk = get_bits_at(key, node->test_bit_index, FanoutPowerBits);
                    current_ptr = node->children[chunk];
                    continue;
                }

                case TAG_JUMP: {
                    ftu = arena.get<FTU>(value);
                    if (!ftu) return ""; // Should not happen
                    current_ptr = ftu->root_node_offset;
                    continue;
                }
            }
        }
    }
    bool insert(std::string_view key, std::string_view value) {
    restart_insertion:
        FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (!ftu) return false;

        if ((ftu->root_node_offset & TAG_MASK) == TAG_EMPTY) {
            ArenaOffset payload_offset = allocate_data_payload(key, value);
            if (payload_offset == 0) return false;
            ftu->root_node_offset = TAG_LEAF | payload_offset;
            return true;
        }

        uint32_t* current_ptr_ref = &ftu->root_node_offset;

        while (true) {
            uint32_t current_ptr = *current_ptr_ref;
            uint32_t tag = current_ptr & TAG_MASK;
            uint32_t val = current_ptr & PTR_MASK;

            switch (tag) {
                case TAG_EMPTY: {
                    ArenaOffset payload_offset = allocate_data_payload(key, value);
                    if (payload_offset == 0) return false;
                    *current_ptr_ref = TAG_LEAF | payload_offset;
                    return true;
                }

                case TAG_JUMP: {
                    ftu = arena.get<FTU>(val);
                    if (!ftu) return false;
                    current_ptr_ref = &ftu->root_node_offset;
                    continue;
                }

                case TAG_INTERNAL: {
                    auto* node = reinterpret_cast<InternalNode<Fanout>*>(ftu->buffer + val);
                    int chunk = get_bits_at(key, node->test_bit_index, FanoutPowerBits);
                    current_ptr_ref = &node->children[chunk];
                    continue;
                }

                case TAG_LEAF: {
                    ArenaOffset old_payload_offset = val;
                    const DataPayload* old_payload = arena.get<DataPayload>(old_payload_offset);
                    if (!old_payload) return false;
                    std::string_view old_key(old_payload->get_data(), old_payload->key_len);

                    if (old_key == key) return false;

                    int crit_bit = find_first_differing_bit(key, old_key);
                    if (crit_bit == -1) return false;

                    int test_bit_index = (crit_bit / FanoutPowerBits) * FanoutPowerBits;

                    size_t node_size = sizeof(InternalNode<Fanout>);
                    if (ftu->nodes_used + node_size > FTU_BUFFER_SIZE) {
                        ArenaOffset new_ftu_offset = allocate_new_ftu();
                        if (new_ftu_offset == 0) return false;
                        FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                        new_ftu->root_node_offset = *current_ptr_ref;
                        *current_ptr_ref = TAG_JUMP | new_ftu_offset;
                        goto restart_insertion;
                    }

                    uint32_t new_node_offset = ftu->nodes_used;
                    ftu->nodes_used += node_size;
                    auto* new_node = reinterpret_cast<InternalNode<Fanout>*>(ftu->buffer + new_node_offset);

                    new_node->test_bit_index = test_bit_index;
                    for (int i = 0; i < Fanout; ++i) new_node->children[i] = TAG_EMPTY;

                    int old_key_chunk = get_bits_at(old_key, test_bit_index, FanoutPowerBits);
                    int new_key_chunk = get_bits_at(key, test_bit_index, FanoutPowerBits);

                    ArenaOffset new_payload_offset = allocate_data_payload(key, value);
                    if (new_payload_offset == 0) return false;

                    new_node->children[old_key_chunk] = TAG_LEAF | old_payload_offset;
                    new_node->children[new_key_chunk] = TAG_LEAF | new_payload_offset;

                    *current_ptr_ref = TAG_INTERNAL | new_node_offset;
                    return true;
                }
            }
        }
    }
};

// --- Implementation 3: Paged Arena ---
// (This implementation was abandoned due to a persistent and unresolvable bug.)

const size_t BENCH_ARENA_SIZE_MB = 1024;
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
        std::cout << "[Sequential] Insertions: " << std::setw(5) << avg_insert_ns << " ns/op." << std::endl;
        seq_tree.advise_memory_usage(MADV_RANDOM);
        long long successful_finds = 0;
        start = std::chrono::high_resolution_clock::now();
        for (int i = 0; i < BENCH_ITEM_COUNT; ++i) { if (seq_tree.find(seq_keys[i]) == "v") { successful_finds++; } }
        end = std::chrono::high_resolution_clock::now();
        duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
        long long avg_get_ns = BENCH_ITEM_COUNT > 0 ? duration.count() / BENCH_ITEM_COUNT : 0;
        std::cout << "[Sequential] Gets:         " << std::setw(5) << avg_get_ns << " ns/op." << std::endl;
        if (successful_finds != BENCH_ITEM_COUNT) { throw std::runtime_error(tree_name + " sequential verification failed! Found " + std::to_string(successful_finds) + " keys, expected " + std::to_string(BENCH_ITEM_COUNT)); }
        std::cout << "[Sequential] Storage:      " << std::setw(5) << (seq_tree.get_storage_used() / (1024*1024)) << " MB" << std::endl;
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
        std::cout << "[Random]     Insertions: " << std::setw(5) << avg_insert_ns << " ns/op." << std::endl;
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
        std::cout << "[Random]     Storage:      " << std::setw(5) << (rand_tree.get_storage_used() / (1024*1024)) << " MB" << std::endl;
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
        run_fractal_tree_benchmark<FractalTree<1>>("ft_fanout_2", BENCH_ARENA_SIZE_MB);
        run_fractal_tree_benchmark<FractalTree<2>>("ft_fanout_4", BENCH_ARENA_SIZE_MB);
        run_fractal_tree_benchmark<FractalTree<3>>("ft_fanout_8", BENCH_ARENA_SIZE_MB);
        run_fractal_tree_benchmark<FractalTree<4>>("ft_fanout_16", BENCH_ARENA_SIZE_MB);
        // run_fractal_tree_benchmark<FractalTree<6>>("ft_fanout_64", BENCH_ARENA_SIZE_MB); // Per user instruction
        // run_fractal_tree_benchmark<paged::FractalTree>("paged_tree", BENCH_ARENA_SIZE_MB); // Abandoned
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
