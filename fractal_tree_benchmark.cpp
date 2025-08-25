#include "fractal_tree_common.h"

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

// --- AOS Node Accessor Helpers ---

constexpr int INSTRUCTION_SLOTS = 2;

// Layout for 32-bit instruction:
// | 1 bit (marker:1) | 15 bits (bit_index) | 8 bits (child_base_idx) | 8 bits (child type bitmap) |
template<int FANOUT>
inline void set_instruction(Node* nodes, uint8_t idx, int bit_index, uint8_t child_base_idx, uint8_t type_bitmap) {
    static_assert(FANOUT <= 8, "This layout only supports FANOUT <= 8");
    uint32_t instruction = 0;
    instruction |= (1U << 31);
    instruction |= ((bit_index & 0x7FFF) << 16);
    instruction |= ((child_base_idx & 0xFF) << 8);
    instruction |= (type_bitmap & 0xFF);

    nodes[idx].data = static_cast<uint16_t>(instruction >> 16);
    nodes[idx+1].data = static_cast<uint16_t>(instruction & 0xFFFF);
}

inline uint32_t get_instruction_data(const Node* nodes, uint8_t idx) {
    return (static_cast<uint32_t>(nodes[idx].data) << 16) | nodes[idx+1].data;
}

inline bool is_instruction(const Node* nodes, uint8_t idx) {
    return (nodes[idx].data >> 15) & 1;
}

inline int get_test_bit_index_from_instr(uint32_t instr) { return (instr >> 16) & 0x7FFF; }
inline uint8_t get_child_base_idx_from_instr(uint32_t instr) { return (instr >> 8) & 0xFF; }
inline uint8_t get_type_bitmap_from_instr(uint32_t instr) { return instr & 0xFF; }

template<int FANOUT>
inline NodeTypeBit get_child_type_bit(uint8_t bitmap, int chunk) {
    return static_cast<NodeTypeBit>((bitmap >> chunk) & 1);
}

inline ArenaOffset get_offset(const Node* nodes, uint8_t idx) {
    if (is_instruction(nodes, idx)) return 0;
    return (static_cast<uint32_t>(nodes[idx].data) << 16) | nodes[idx + 1].data;
}

inline void set_offset(Node* nodes, uint8_t idx, ArenaOffset offset) {
    nodes[idx].data = static_cast<uint16_t>(offset >> 16);
    nodes[idx + 1].data = static_cast<uint16_t>(offset & 0xFFFF);
}


template<int FANOUT>
class FractalTree {
    static_assert((FANOUT & (FANOUT - 1)) == 0 && FANOUT >= 2 && FANOUT <= 8, "FANOUT must be a power of 2 between 2 and 8");
    MmapArena arena;
    ArenaOffset root_ftu_offset;

    ArenaOffset allocate_new_ftu() {
        ArenaOffset ftu_offset = arena.allocate(sizeof(FTU));
        if (ftu_offset == 0) throw std::runtime_error("Arena out of memory for new FTU");
        FTU* ftu = arena.get<FTU>(ftu_offset);
        ftu->magic = FTU_MAGIC_NUMBER;
        ftu->nodes_used = 0;
        ftu->root_node_type = CT_UNUSED;
        memset(ftu->nodes, 0, sizeof(Node) * FTU_NODE_CAPACITY);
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
    size_t get_storage_usage() const { return arena.get_used(); }
    std::string get_name() const {
        return "FractalTree (AOS, F" + std::to_string(FANOUT) + ")";
    }

    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) return "";

        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;

        while (true) {
            switch (current_type) {
                case CT_INTERNAL: {
                    if (!aos::is_instruction(ftu->nodes, node_idx)) return "";

                    uint32_t instr = aos::get_instruction_data(ftu->nodes, node_idx);
                    int bit_index = aos::get_test_bit_index_from_instr(instr);
                    int chunk = get_chunk_at<FANOUT>(key, bit_index);
                    uint8_t type_bitmap = get_type_bitmap_from_instr(instr);
                    NodeTypeBit child_type = aos::get_child_type_bit<FANOUT>(type_bitmap, chunk);

                    uint8_t child_base_idx = aos::get_child_base_idx_from_instr(instr);
                    uint8_t child_node_idx = child_base_idx + chunk * INSTRUCTION_SLOTS;

                    if (child_type == NTB_INTERNAL) {
                        node_idx = child_node_idx;
                    } else { // NTB_OFFSET
                        ArenaOffset offset = aos::get_offset(ftu->nodes, child_node_idx);
                        if (offset == 0) return "";

                        const FTU* target_ftu_header = arena.get<const FTU>(offset);
                        if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                            ftu = target_ftu_header;
                            node_idx = 0;
                            current_type = ftu->root_node_type;
                        } else {
                            const DataPayload* payload = arena.get<DataPayload>(offset);
                            if (!payload) return "";
                            std::string_view stored_key(payload->get_data(), payload->key_len);
                            if (key == stored_key) {
                                return std::string(payload->get_data() + payload->key_len, payload->val_len);
                            }
                            return "";
                        }
                    }
                    break;
                }
                case CT_JUMP: {
                    ArenaOffset offset = aos::get_offset(ftu->nodes, node_idx);
                    ftu = arena.get<FTU>(offset);
                    if (!ftu) return "";
                    current_type = ftu->root_node_type;
                    node_idx = 0;
                    break;
                }
                case CT_LEAF: {
                    ArenaOffset offset = aos::get_offset(ftu->nodes, node_idx);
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
        static int insert_count = 0;
        insert_count++;
        bool debug = false;

        if (debug) fprintf(stderr, "\n--- AOS Insert #%d, key: %s ---\n", insert_count, std::string(key).c_str());

        FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) {
            if (debug) fprintf(stderr, "Tree is empty. Creating root leaf.\n");
            ArenaOffset data_offset = allocate_data_payload(key, value);
            aos::set_offset(ftu->nodes, 0, data_offset);
            ftu->root_node_type = CT_LEAF;
            ftu->nodes_used = 2;
            return true;
        }

    restart_insertion:
        ftu = arena.get<FTU>(root_ftu_offset);
        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;
        FTU* parent_ftu = nullptr;
        uint8_t parent_instr_idx = 0;
        int chunk_in_parent = 0;

        while (true) {
            if (debug) fprintf(stderr, "Loop start. type: %d, node_idx: %d, ftu_nodes_used: %d\n", current_type, node_idx, ftu->nodes_used);

            if (current_type == CT_INTERNAL) {
                if (!aos::is_instruction(ftu->nodes, node_idx)) {
                    if (debug) fprintf(stderr, "ERROR: Expected instruction at node_idx %d\n", node_idx);
                    return false;
                }

                uint32_t instr = aos::get_instruction_data(ftu->nodes, node_idx);
                int bit_index = aos::get_test_bit_index_from_instr(instr);
                int chunk = get_chunk_at<FANOUT>(key, bit_index);
                uint8_t type_bitmap = get_type_bitmap_from_instr(instr);
                NodeTypeBit child_type = aos::get_child_type_bit<FANOUT>(type_bitmap, chunk);

                uint8_t child_base_idx = aos::get_child_base_idx_from_instr(instr);
                uint8_t child_node_idx = child_base_idx + chunk * INSTRUCTION_SLOTS;

                if (debug) fprintf(stderr, "INTERNAL: bit_idx:%d, chunk:%d, child_type:%d, child_node_idx:%d\n", bit_index, chunk, child_type, child_node_idx);

                if (child_type == NTB_INTERNAL && aos::get_instruction_data(ftu->nodes, child_node_idx) == 0) {
                    if (debug) fprintf(stderr, "INTERNAL: Found empty slot for new leaf at child_node_idx %d\n", child_node_idx);
                    ArenaOffset data_offset = allocate_data_payload(key, value);
                    aos::set_offset(ftu->nodes, child_node_idx, data_offset);
                    type_bitmap |= (1 << chunk);
                    aos::set_instruction<FANOUT>(ftu->nodes, node_idx, bit_index, child_base_idx, type_bitmap);
                    return true;
                }

                parent_ftu = ftu;
                parent_instr_idx = node_idx;
                chunk_in_parent = chunk;
                node_idx = child_node_idx;

                if (child_type == NTB_INTERNAL) {
                    current_type = CT_INTERNAL;
                } else {
                    ArenaOffset offset = aos::get_offset(ftu->nodes, node_idx);
                    const FTU* target_ftu_header = arena.get<const FTU>(offset);
                    if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                        current_type = CT_JUMP;
                    } else {
                        current_type = CT_LEAF;
                    }
                }
                continue;
            }
            if (current_type == CT_JUMP) {
                ArenaOffset offset = aos::get_offset(ftu->nodes, node_idx);
                if (debug) fprintf(stderr, "JUMP: to offset %u\n", offset);
                ftu = arena.get<FTU>(offset);
                if (!ftu) return false;
                current_type = ftu->root_node_type;
                node_idx = 0;
                parent_ftu = nullptr;
                continue;
            }
            if (current_type == CT_LEAF) {
                ArenaOffset leaf_offset = aos::get_offset(ftu->nodes, node_idx);
                if (debug) fprintf(stderr, "LEAF: at node_idx %d, offset %u\n", node_idx, leaf_offset);

                if (leaf_offset == 0) {
                    fprintf(stderr, "CRITICAL ERROR: Reached LEAF state with null offset. Parent instruction is likely corrupt.\n");
                    return false;
                }

                const DataPayload* payload = arena.get<DataPayload>(leaf_offset);
                if (!payload) return false;
                std::string_view existing_key(payload->get_data(), payload->key_len);
                if (existing_key == key) return false;

                int crit_bit = find_first_differing_bit(key, existing_key);
                if (crit_bit == -1) return false;

                constexpr int CHUNK_BITS = log2_const(FANOUT);
                int test_bit_idx = crit_bit - (crit_bit % CHUNK_BITS);
                if (debug) fprintf(stderr, "LEAF: Splitting. crit_bit:%d, test_bit_idx:%d\n", crit_bit, test_bit_idx);

                uint8_t required_space = INSTRUCTION_SLOTS + (FANOUT * INSTRUCTION_SLOTS);
                if (ftu->nodes_used + required_space > FTU_NODE_CAPACITY) {
                    if (debug) fprintf(stderr, "LEAF: FTU full. Splitting FTU.\n");
                    ArenaOffset new_ftu_offset = allocate_new_ftu();
                    FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                    aos::set_offset(new_ftu->nodes, 0, leaf_offset);
                    new_ftu->root_node_type = CT_LEAF;
                    new_ftu->nodes_used = 2;
                    aos::set_offset(ftu->nodes, node_idx, new_ftu_offset);
                    goto restart_insertion;
                } else {
                    uint8_t new_instr_idx = node_idx;
                    uint8_t new_child_base_idx = ftu->nodes_used;
                    ftu->nodes_used += (FANOUT * INSTRUCTION_SLOTS);

                    int new_key_chunk = get_chunk_at<FANOUT>(key, test_bit_idx);
                    int old_key_chunk = get_chunk_at<FANOUT>(existing_key, test_bit_idx);

                    if (debug) fprintf(stderr, "LEAF: new_instr_idx:%d, new_child_base_idx:%d, new_key_chunk:%d, old_key_chunk:%d\n", new_instr_idx, new_child_base_idx, new_key_chunk, old_key_chunk);

                    uint8_t new_bitmap = (1 << new_key_chunk) | (1 << old_key_chunk);
                    aos::set_instruction<FANOUT>(ftu->nodes, new_instr_idx, test_bit_idx, new_child_base_idx, new_bitmap);

                    ArenaOffset new_data_offset = allocate_data_payload(key, value);

                    uint8_t new_key_child_idx = new_child_base_idx + new_key_chunk * INSTRUCTION_SLOTS;
                    uint8_t old_key_child_idx = new_child_base_idx + old_key_chunk * INSTRUCTION_SLOTS;

                    aos::set_offset(ftu->nodes, new_key_child_idx, new_data_offset);
                    aos::set_offset(ftu->nodes, old_key_child_idx, leaf_offset);

                    if (parent_ftu) {
                        uint32_t p_instr = aos::get_instruction_data(parent_ftu->nodes, parent_instr_idx);
                        uint8_t p_bitmap = get_type_bitmap_from_instr(p_instr);
                        p_bitmap &= ~(1 << chunk_in_parent); // Set to NTB_INTERNAL
                        aos::set_instruction<FANOUT>(parent_ftu->nodes, parent_instr_idx, get_test_bit_index_from_instr(p_instr), get_child_base_idx_from_instr(p_instr), p_bitmap);
                    } else {
                        ftu->root_node_type = CT_INTERNAL;
                    }
                    return true;
                }
            }
            return false;
        }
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

// --- SOA Node Accessor Helpers ---
constexpr int INSTRUCTION_SLOTS = 2;
template<int FANOUT>
inline void set_instruction(FTU* ftu, uint8_t idx, int bit_index, uint8_t child_base_idx, uint8_t type_bitmap) {
    static_assert(FANOUT <= 8, "This layout only supports FANOUT <= 8");
    uint32_t instruction = 0;
    instruction |= (1U << 31);
    instruction |= ((bit_index & 0x7FFF) << 16);
    instruction |= ((child_base_idx & 0xFF) << 8);
    instruction |= (type_bitmap & 0xFF);
    ftu->node_data[idx] = static_cast<uint16_t>(instruction >> 16);
    ftu->node_data[idx+1] = static_cast<uint16_t>(instruction & 0xFFFF);
}
inline uint32_t get_instruction_data(const FTU* ftu, uint8_t idx) { return (static_cast<uint32_t>(ftu->node_data[idx]) << 16) | ftu->node_data[idx+1]; }
inline bool is_instruction(const FTU* ftu, uint8_t idx) { return (ftu->node_data[idx] >> 15) & 1; }
inline int get_test_bit_index_from_instr(uint32_t instr) { return (instr >> 16) & 0x7FFF; }
inline uint8_t get_child_base_idx_from_instr(uint32_t instr) { return (instr >> 8) & 0xFF; }
inline uint8_t get_type_bitmap_from_instr(uint32_t instr) { return instr & 0xFF; }
template<int FANOUT>
inline NodeTypeBit get_child_type_bit(uint8_t bitmap, int chunk) { return static_cast<NodeTypeBit>((bitmap >> chunk) & 1); }
inline ArenaOffset get_offset(const FTU* ftu, uint8_t idx) { if (is_instruction(ftu, idx)) return 0; return (static_cast<uint32_t>(ftu->node_data[idx]) << 16) | ftu->node_data[idx + 1]; }
inline void set_offset(FTU* ftu, uint8_t idx, ArenaOffset offset) { ftu->node_data[idx] = static_cast<uint16_t>(offset >> 16); ftu->node_data[idx + 1] = static_cast<uint16_t>(offset & 0xFFFF); }


template<int FANOUT>
class FractalTree {
    static_assert((FANOUT & (FANOUT - 1)) == 0 && FANOUT >= 2 && FANOUT <= 8, "FANOUT must be a power of 2 between 2 and 8");
    MmapArena arena;
    ArenaOffset root_ftu_offset;

    ArenaOffset allocate_new_ftu() {
        ArenaOffset ftu_offset = arena.allocate(sizeof(FTU));
        if (ftu_offset == 0) throw std::runtime_error("Arena out of memory for new FTU");
        FTU* ftu = arena.get<FTU>(ftu_offset);
        ftu->magic = FTU_MAGIC_NUMBER;
        ftu->nodes_used = 0;
        ftu->root_node_type = CT_UNUSED;
        memset(ftu->node_data, 0, sizeof(uint16_t) * FTU_NODE_CAPACITY);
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
    size_t get_storage_usage() const { return arena.get_used(); }
    std::string get_name() const {
        return "FractalTree (SOA, F" + std::to_string(FANOUT) + ")";
    }

    std::string find(std::string_view key) const {
        const FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) return "";
        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;
        while (true) {
            switch (current_type) {
                case CT_INTERNAL: {
                    if (!soa::is_instruction(ftu, node_idx)) return "";
                    uint32_t instr = soa::get_instruction_data(ftu, node_idx);
                    int bit_index = soa::get_test_bit_index_from_instr(instr);
                    int chunk = get_chunk_at<FANOUT>(key, bit_index);
                    uint8_t type_bitmap = get_type_bitmap_from_instr(instr);
                    NodeTypeBit child_type = soa::get_child_type_bit<FANOUT>(type_bitmap, chunk);
                    uint8_t child_base_idx = soa::get_child_base_idx_from_instr(instr);
                    uint8_t child_node_idx = child_base_idx + chunk * INSTRUCTION_SLOTS;
                    if (child_type == NTB_INTERNAL) {
                        node_idx = child_node_idx;
                    } else { // NTB_OFFSET
                        ArenaOffset offset = soa::get_offset(ftu, child_node_idx);
                        if (offset == 0) return "";
                        const FTU* target_ftu_header = arena.get<const FTU>(offset);
                        if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                            ftu = target_ftu_header;
                            node_idx = 0;
                            current_type = ftu->root_node_type;
                        } else {
                            const DataPayload* payload = arena.get<DataPayload>(offset);
                            if (!payload) return "";
                            std::string_view stored_key(payload->get_data(), payload->key_len);
                            if (key == stored_key) return std::string(payload->get_data() + payload->key_len, payload->val_len);
                            return "";
                        }
                    }
                    break;
                }
                case CT_JUMP: {
                    ArenaOffset offset = soa::get_offset(ftu, node_idx);
                    ftu = arena.get<FTU>(offset);
                    if (!ftu) return "";
                    current_type = ftu->root_node_type;
                    node_idx = 0;
                    break;
                }
                case CT_LEAF: {
                    ArenaOffset offset = soa::get_offset(ftu, node_idx);
                    const DataPayload* payload = arena.get<DataPayload>(offset);
                    if (!payload) return "";
                    std::string_view stored_key(payload->get_data(), payload->key_len);
                    if (key == stored_key) return std::string(payload->get_data() + payload->key_len, payload->val_len);
                    return "";
                }
                case CT_UNUSED: default: return "";
            }
        }
    }

    bool insert(std::string_view key, std::string_view value) {
        static int insert_count_soa = 0;
        insert_count_soa++;
        bool debug = false;

        if (debug) fprintf(stderr, "\n--- SOA Insert #%d, key: %s ---\n", insert_count_soa, std::string(key).c_str());

        FTU* ftu = arena.get<FTU>(root_ftu_offset);
        if (ftu->root_node_type == CT_UNUSED) {
            if (debug) fprintf(stderr, "Tree is empty. Creating root leaf.\n");
            ArenaOffset data_offset = allocate_data_payload(key, value);
            soa::set_offset(ftu, 0, data_offset);
            ftu->root_node_type = CT_LEAF;
            ftu->nodes_used = 2;
            return true;
        }

    restart_insertion:
        ftu = arena.get<FTU>(root_ftu_offset);
        ChildType current_type = ftu->root_node_type;
        uint8_t node_idx = 0;
        FTU* parent_ftu = nullptr;
        uint8_t parent_instr_idx = 0;
        int chunk_in_parent = 0;

        while (true) {
            if (debug) fprintf(stderr, "Loop start. type: %d, node_idx: %d, ftu_nodes_used: %d\n", current_type, node_idx, ftu->nodes_used);

            if (current_type == CT_INTERNAL) {
                if (!soa::is_instruction(ftu, node_idx)) {
                    if (debug) fprintf(stderr, "ERROR: Expected instruction at node_idx %d\n", node_idx);
                    return false;
                }

                uint32_t instr = soa::get_instruction_data(ftu, node_idx);
                int bit_index = soa::get_test_bit_index_from_instr(instr);
                int chunk = get_chunk_at<FANOUT>(key, bit_index);
                uint8_t type_bitmap = get_type_bitmap_from_instr(instr);
                NodeTypeBit child_type = soa::get_child_type_bit<FANOUT>(type_bitmap, chunk);

                uint8_t child_base_idx = soa::get_child_base_idx_from_instr(instr);
                uint8_t child_node_idx = child_base_idx + chunk * INSTRUCTION_SLOTS;

                if (debug) fprintf(stderr, "INTERNAL: bit_idx:%d, chunk:%d, child_type:%d, child_node_idx:%d\n", bit_index, chunk, child_type, child_node_idx);

                if (child_type == NTB_INTERNAL && soa::get_instruction_data(ftu, child_node_idx) == 0) {
                    if (debug) fprintf(stderr, "INTERNAL: Found empty slot for new leaf at child_node_idx %d\n", child_node_idx);
                    ArenaOffset data_offset = allocate_data_payload(key, value);
                    soa::set_offset(ftu, child_node_idx, data_offset);
                    type_bitmap |= (1 << chunk);
                    soa::set_instruction<FANOUT>(ftu, node_idx, bit_index, child_base_idx, type_bitmap);
                    return true;
                }

                parent_ftu = ftu;
                parent_instr_idx = node_idx;
                chunk_in_parent = chunk;
                node_idx = child_node_idx;

                if (child_type == NTB_INTERNAL) {
                    current_type = CT_INTERNAL;
                } else {
                    ArenaOffset offset = soa::get_offset(ftu, node_idx);
                    const FTU* target_ftu_header = arena.get<const FTU>(offset);
                    if (target_ftu_header && target_ftu_header->magic == FTU_MAGIC_NUMBER) {
                        current_type = CT_JUMP;
                    } else {
                        current_type = CT_LEAF;
                    }
                }
                continue;
            }
            if (current_type == CT_JUMP) {
                ArenaOffset offset = soa::get_offset(ftu, node_idx);
                if (debug) fprintf(stderr, "JUMP: to offset %u\n", offset);
                ftu = arena.get<FTU>(offset);
                if (!ftu) return false;
                current_type = ftu->root_node_type;
                node_idx = 0;
                parent_ftu = nullptr;
                continue;
            }
            if (current_type == CT_LEAF) {
                ArenaOffset leaf_offset = soa::get_offset(ftu, node_idx);
                if (debug) fprintf(stderr, "LEAF: at node_idx %d, offset %u\n", node_idx, leaf_offset);

                if (leaf_offset == 0) {
                    fprintf(stderr, "CRITICAL ERROR: Reached LEAF state with null offset. Parent instruction is likely corrupt.\n");
                    return false;
                }

                const DataPayload* payload = arena.get<DataPayload>(leaf_offset);
                if (!payload) return false;
                std::string_view existing_key(payload->get_data(), payload->key_len);
                if (existing_key == key) return false;

                int crit_bit = find_first_differing_bit(key, existing_key);
                if (crit_bit == -1) return false;

                constexpr int CHUNK_BITS = log2_const(FANOUT);
                int test_bit_idx = crit_bit - (crit_bit % CHUNK_BITS);
                if (debug) fprintf(stderr, "LEAF: Splitting. crit_bit:%d, test_bit_idx:%d\n", crit_bit, test_bit_idx);

                uint8_t required_space = INSTRUCTION_SLOTS + (FANOUT * INSTRUCTION_SLOTS);
                if (ftu->nodes_used + required_space > FTU_NODE_CAPACITY) {
                    if (debug) fprintf(stderr, "LEAF: FTU full. Splitting FTU.\n");
                    ArenaOffset new_ftu_offset = allocate_new_ftu();
                    FTU* new_ftu = arena.get<FTU>(new_ftu_offset);
                    soa::set_offset(new_ftu, 0, leaf_offset);
                    new_ftu->root_node_type = CT_LEAF;
                    new_ftu->nodes_used = 2;
                    soa::set_offset(ftu, node_idx, new_ftu_offset);
                    goto restart_insertion;
                } else {
                    uint8_t new_instr_idx = node_idx;
                    uint8_t new_child_base_idx = ftu->nodes_used;
                    ftu->nodes_used += (FANOUT * INSTRUCTION_SLOTS);

                    int new_key_chunk = get_chunk_at<FANOUT>(key, test_bit_idx);
                    int old_key_chunk = get_chunk_at<FANOUT>(existing_key, test_bit_idx);

                    if (debug) fprintf(stderr, "LEAF: new_instr_idx:%d, new_child_base_idx:%d, new_key_chunk:%d, old_key_chunk:%d\n", new_instr_idx, new_child_base_idx, new_key_chunk, old_key_chunk);

                    uint8_t new_bitmap = (1 << new_key_chunk) | (1 << old_key_chunk);
                    soa::set_instruction<FANOUT>(ftu, new_instr_idx, test_bit_idx, new_child_base_idx, new_bitmap);

                    ArenaOffset new_data_offset = allocate_data_payload(key, value);

                    uint8_t new_key_child_idx = new_child_base_idx + new_key_chunk * INSTRUCTION_SLOTS;
                    uint8_t old_key_child_idx = new_child_base_idx + old_key_chunk * INSTRUCTION_SLOTS;

                    soa::set_offset(ftu, new_key_child_idx, new_data_offset);
                    soa::set_offset(ftu, old_key_child_idx, leaf_offset);

                    if (parent_ftu) {
                        uint32_t p_instr = soa::get_instruction_data(parent_ftu, parent_instr_idx);
                        uint8_t p_bitmap = get_type_bitmap_from_instr(p_instr);
                        p_bitmap &= ~(1 << chunk_in_parent); // Set to NTB_INTERNAL
                        soa::set_instruction<FANOUT>(parent_ftu, parent_instr_idx, get_test_bit_index_from_instr(p_instr), get_child_base_idx_from_instr(p_instr), p_bitmap);
                    } else {
                        ftu->root_node_type = CT_INTERNAL;
                    }
                    return true;
                }
            }
            return false;
        }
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
        std::cout << "[Sequential] Insertions: " << std::setw(5) << avg_insert_ns << " ns/op." << std::endl;
        double storage_used_mb = static_cast<double>(seq_tree.get_storage_usage()) / (1024.0 * 1024.0);
        std::cout << "[Sequential] Storage Used: " << std::fixed << std::setprecision(2) << storage_used_mb << " MB" << std::endl;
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
        double storage_used_mb = static_cast<double>(rand_tree.get_storage_usage()) / (1024.0 * 1024.0);
        std::cout << "[Random]     Storage Used: " << std::fixed << std::setprecision(2) << storage_used_mb << " MB" << std::endl;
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

template<template<int> class TreeType>
void run_single_fanout_benchmark(const std::string& prefix, int fanout) {
    // Note: This switch will need to be updated if FANOUT > 8 is supported.
    switch (fanout) {
        case 2: run_fractal_tree_benchmark<TreeType<2>>(prefix + "_f2", BENCH_ARENA_SIZE_MB); break;
        case 4: run_fractal_tree_benchmark<TreeType<4>>(prefix + "_f4", BENCH_ARENA_SIZE_MB); break;
        case 8: run_fractal_tree_benchmark<TreeType<8>>(prefix + "_f8", BENCH_ARENA_SIZE_MB); break;
        // case 16: run_fractal_tree_benchmark<TreeType<16>>(prefix + "_f16", BENCH_ARENA_SIZE_MB); break;
        // case 64: run_fractal_tree_benchmark<TreeType<64>>(prefix + "_f64", BENCH_ARENA_SIZE_MB); break;
        default: throw std::invalid_argument("Unsupported fanout value");
    }
}

int main() {
    try {
        const std::vector<int> fanouts = {2, 4, 8}; //, 16, 64};
        for (int fanout : fanouts) {
            run_single_fanout_benchmark<aos::FractalTree>("aos_tree", fanout);
            std::cout << std::endl;
        }
        for (int fanout : fanouts) {
            run_single_fanout_benchmark<soa::FractalTree>("soa_tree", fanout);
            std::cout << std::endl;
        }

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
