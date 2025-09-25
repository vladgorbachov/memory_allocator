#pragma once
#include <memory_resource>
#include <vector>
#include <cstddef>
#include <algorithm>
#include <new>
#include <cassert>
#include <limits>
#include <bit> // C++20 for std::bit_cast

/*
 * Fast monotonic memory resource optimized for request-scoped allocations.
 * Grows chunks geometrically and releases everything at once.
 * Perfect for scenarios where you allocate a lot during request processing
 * and then throw it all away.
 * 
 * Note: This class is not thread-safe.
 *
 */
class GrowthMonotonicResource : public std::pmr::memory_resource {
public:
    static constexpr std::size_t DEFAULT_INITIAL_SIZE = 1ULL << 20; // 1MB //
    static constexpr std::size_t DEFAULT_MAX_CAPACITY = 64ULL << 30; // 64GB //
    
    explicit GrowthMonotonicResource(
        std::size_t initial_chunk_bytes = DEFAULT_INITIAL_SIZE,
        std::size_t max_capacity_bytes = DEFAULT_MAX_CAPACITY,
        std::pmr::memory_resource* upstream_resource = std::pmr::get_default_resource()
    ) noexcept 
        : upstream_allocator_(upstream_resource),
          max_total_capacity_(std::max(max_capacity_bytes, MIN_CHUNK_SIZE)),
          next_chunk_target_size_(align_to_boundary(std::max(initial_chunk_bytes, MIN_CHUNK_SIZE))),
          current_chunk_{nullptr, 0},
          current_offset_(0),
          total_bytes_used_(0),
          total_capacity_(0)
    {
        assert(upstream_allocator_ != nullptr); // Ensure valid upstream to prevent null dereference.
        chunks_.reserve(16); // Preallocate to reduce reallocations during growth.
    }

    GrowthMonotonicResource(const GrowthMonotonicResource&) = delete;
    GrowthMonotonicResource& operator=(const GrowthMonotonicResource&) = delete;
    GrowthMonotonicResource(GrowthMonotonicResource&&) = delete;
    GrowthMonotonicResource& operator=(GrowthMonotonicResource&&) = delete;

    ~GrowthMonotonicResource() override {
        cleanup_all_chunks();
    }

    void release() noexcept {
        cleanup_all_chunks();
        reset_state();
    }

    [[nodiscard]] std::size_t bytes_used() const noexcept { 
        return total_bytes_used_; 
    }
    
    [[nodiscard]] std::size_t total_capacity() const noexcept {
        return total_capacity_;
    }
    
    [[nodiscard]] std::size_t chunk_count() const noexcept {
        return chunks_.size();
    }

private:
    static constexpr std::size_t MEMORY_ALIGNMENT = alignof(std::max_align_t);
    static constexpr std::size_t MIN_CHUNK_SIZE = 1ULL << 20; // 1MB //Minimum to avoid too many small allocations.
    static constexpr std::size_t ALIGNMENT_HEADROOM = 512; // Buffer for custom alignments.

    struct MemoryChunk {
        std::byte* ptr = nullptr;
        std::size_t size = 0;
    };

    std::pmr::memory_resource* upstream_allocator_;
    std::vector<MemoryChunk> chunks_;
    MemoryChunk current_chunk_;
    std::size_t current_offset_;
    std::size_t total_bytes_used_;
    std::size_t max_total_capacity_;
    std::size_t next_chunk_target_size_;
    std::size_t total_capacity_;

    static constexpr std::size_t align_to_boundary(std::size_t value, std::size_t alignment = MEMORY_ALIGNMENT) noexcept {
        // Prevent overflow in alignment calculation.
        if (value > std::numeric_limits<std::size_t>::max() - alignment) {
            return value;
        }
        return (value + alignment - 1) / alignment * alignment;
    }

    [[nodiscard]] void* try_bump_allocate(std::size_t bytes, std::size_t alignment) noexcept {
        if (!current_chunk_.ptr) {
            return nullptr;
        }

        std::byte* chunk_base = current_chunk_.ptr;
        std::size_t aligned_offset = current_offset_;

        // Fast path for standard alignment 
        if (alignment <= MEMORY_ALIGNMENT) {
            if (current_offset_ + bytes > current_chunk_.size) {
                return nullptr;
            }
        } else {
            auto current_pos = reinterpret_cast<std::uintptr_t>(chunk_base + current_offset_);
            auto aligned_pos = align_to_boundary(current_pos, alignment);
            aligned_offset = aligned_pos - reinterpret_cast<std::uintptr_t>(chunk_base);
            if (aligned_offset >= current_chunk_.size || bytes > current_chunk_.size - aligned_offset) {
                return nullptr;
            }
        }

        std::size_t old_offset = current_offset_;
        current_offset_ = aligned_offset + bytes;
        total_bytes_used_ += current_offset_ - old_offset;
        return chunk_base + aligned_offset;
    }

    [[nodiscard]] void* allocate_new_chunk_and_satisfy(std::size_t bytes, std::size_t alignment) {
        std::size_t required_size = bytes + alignment + ALIGNMENT_HEADROOM;
        std::size_t target_chunk_size = next_chunk_target_size_;
        
        while (target_chunk_size < required_size) {
            if (target_chunk_size > std::numeric_limits<std::size_t>::max() / 2) {
                target_chunk_size = required_size;
                break;
            }
            target_chunk_size *= 2; // Geometric growth for amortized O(1) allocations.
        }

        if (total_capacity_ >= max_total_capacity_) {
            throw std::bad_alloc(); // Enforce capacity limit to prevent OOM.
        }
        
        std::size_t remaining_capacity = max_total_capacity_ - total_capacity_;
        if (target_chunk_size > remaining_capacity) {
            target_chunk_size = remaining_capacity;
            if (target_chunk_size < required_size) {
                throw std::bad_alloc();
            }
        }

        
        std::byte* new_memory = static_cast<std::byte*>(
            upstream_allocator_->allocate(target_chunk_size, std::max(alignment, MEMORY_ALIGNMENT))
        );

        // Update state
        chunks_.emplace_back(MemoryChunk{new_memory, target_chunk_size});
        current_chunk_ = chunks_.back();
        current_offset_ = 0;
        total_capacity_ += target_chunk_size;

        if (target_chunk_size >= next_chunk_target_size_) {
            next_chunk_target_size_ = target_chunk_size;
            if (next_chunk_target_size_ <= std::numeric_limits<std::size_t>::max() / 2) {
                next_chunk_target_size_ *= 2;
            }
        }

        void* result = try_bump_allocate(bytes, alignment);
        assert(result != nullptr);
        return result;
    }

    void cleanup_all_chunks() noexcept {
        for (const auto& chunk : chunks_) {
            if (chunk.ptr) {
                upstream_allocator_->deallocate(chunk.ptr, chunk.size, MEMORY_ALIGNMENT);
            }
        } 
    }
    
    void reset_state() noexcept {
        chunks_.clear();
        current_chunk_ = MemoryChunk{};
        current_offset_ = 0;
        total_bytes_used_ = 0;
        total_capacity_ = 0; // Reset all state for reuse.
        // Reset chunk size to initial value to prevent unbounded growth
        next_chunk_target_size_ = align_to_boundary(std::max(DEFAULT_INITIAL_SIZE, MIN_CHUNK_SIZE));
    }

    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (bytes == 0) {
            bytes = 1; 
        }

        if (void* result = try_bump_allocate(bytes, alignment)) {
            return result;
        }

        return allocate_new_chunk_and_satisfy(bytes, alignment);
    }

    void do_deallocate(void*, std::size_t, std::size_t) override {
        
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other; 
    }
};
