#include "fractal_tree.hpp"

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
        run_fractal_tree_benchmark<soa::FractalTree>("soa_tree", BENCH_ARENA_SIZE_MB);
        std::cout << "\n" << std::string(80, '-') << "\n" << std::endl;
        run_fractal_tree_benchmark<soa_4c::FractalTree>("soa_4c_tree", BENCH_ARENA_SIZE_MB);
        std::cout << "\n" << std::string(80, '-') << "\n" << std::endl;
        run_fractal_tree_benchmark<soa_8c::FractalTree>("soa_8c_tree", BENCH_ARENA_SIZE_MB);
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
