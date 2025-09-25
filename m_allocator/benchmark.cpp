#include "allocator.hpp"
#include <memory_resource>
#include <vector>
#include <chrono>
#include <iostream>
#include <iomanip>
#include <random>
#include <thread>
#include <mutex>
#include <functional>

// Benchmark settings
namespace BenchmarkSettings {
    constexpr std::size_t small_alloc_size = 64;
    constexpr std::size_t large_alloc_size = 4096;
    constexpr int num_iterations = 100;
    constexpr int num_allocations = 1000;
    constexpr int num_threads = 4;
}

// Thread-local RNG
thread_local std::mt19937 rng{std::random_device{}()};
std::uniform_int_distribution<std::size_t> size_dist(16, 1024);

// Console mutex
std::mutex console_mutex;

// Measure allocation time
double measure_allocation_time(
    const std::string& test_name,
    std::size_t alloc_size,
    std::function<void*(std::size_t)> alloc_func,
    std::function<void(void*, std::size_t)> dealloc_func
) {
    std::vector<void*> pointers;
    pointers.reserve(BenchmarkSettings::num_allocations);

    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < BenchmarkSettings::num_iterations; ++i) {
        pointers.clear();

        for (int j = 0; j < BenchmarkSettings::num_allocations; ++j) {
            std::size_t size = alloc_size ? alloc_size : size_dist(rng);
            void* ptr = alloc_func(size);
            if (ptr) pointers.push_back(ptr);
        }

        for (void* ptr : pointers) {
            if (ptr) dealloc_func(ptr, alloc_size ? alloc_size : size_dist(rng));
        }
    }

    auto end = std::chrono::high_resolution_clock::now();
    auto duration_ms = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count() / 1000.0;

    {
        std::lock_guard<std::mutex> lock(console_mutex);
        std::cout << std::fixed << std::setprecision(3);
        std::cout << test_name << " (size=" << (alloc_size ? std::to_string(alloc_size) : "random 16-1024") 
                  << " bytes): " << duration_ms << " ms for " 
                  << BenchmarkSettings::num_iterations << " iterations ("
                  << BenchmarkSettings::num_allocations << " allocs each)\n";
    }

    return duration_ms;
}

// Measure release time
double measure_release_time(GrowthMonotonicResource& arena, std::size_t alloc_size) {
    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < BenchmarkSettings::num_iterations; ++i) {
        int j = 0;
        try {
            for (j = 0; j < BenchmarkSettings::num_allocations; ++j) {
                std::size_t size = alloc_size ? alloc_size : size_dist(rng);
                (void)arena.allocate(size);
            }
        } catch (const std::bad_alloc& e) {
            std::cerr << "\nDEBUG: bad_alloc in iteration " << i 
                      << "\n  bytes_used: " << arena.bytes_used() 
                      << "\n  total_capacity: " << arena.total_capacity() 
                      << "\n  chunk_count: " << arena.chunk_count() 
                      << "\n  allocation size: " << (alloc_size ? alloc_size : size_dist(rng))
                      << "\n  allocations done: " << j << " of " << BenchmarkSettings::num_allocations
                      << std::endl;
            throw;
        }
        arena.release();
    }

    auto end = std::chrono::high_resolution_clock::now();
    auto duration_ms = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count() / 1000.0;

    {
        std::lock_guard<std::mutex> lock(console_mutex);
        std::cout << std::fixed << std::setprecision(3);
        std::cout << "GrowthMonotonicResource::release (size=" << (alloc_size ? std::to_string(alloc_size) : "random 16-1024")
                  << " bytes): " << duration_ms << " ms for " 
                  << BenchmarkSettings::num_iterations << " releases\n";
    }

    return duration_ms;
}

// Measure multithreaded allocation
void measure_multithreaded_allocation(int num_threads, std::size_t alloc_size) {
    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    auto worker = [&](int /* thread_id */) {
        GrowthMonotonicResource arena(4 * 1024 * 1024, 32ULL * 1024 * 1024 * 1024);
        for (int i = 0; i < BenchmarkSettings::num_iterations; ++i) {
            for (int j = 0; j < BenchmarkSettings::num_allocations; ++j) {
                std::size_t size = alloc_size ? alloc_size : size_dist(rng);
                void* ptr = arena.allocate(size);
                (void)ptr;
            }
            arena.release();
        }
    };

    auto start = std::chrono::high_resolution_clock::now();
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back(worker, t);
    }

    for (auto& thread : threads) {
        thread.join();
    }

    auto end = std::chrono::high_resolution_clock::now();
    auto duration_ms = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count() / 1000.0;

    {
        std::lock_guard<std::mutex> lock(console_mutex);
        std::cout << std::fixed << std::setprecision(3);
        std::cout << "Multithreaded GrowthMonotonicResource (size=" << (alloc_size ? std::to_string(alloc_size) : "random 16-1024")
                  << ", threads=" << num_threads << "): " << duration_ms 
                  << " ms for " << BenchmarkSettings::num_iterations << " iterations\n";
    }
}

// Run benchmarks
void run_benchmarks() {
    std::cout << "\n=== Memory Allocator Benchmark ===\n";
    std::cout << "Testing with " << BenchmarkSettings::num_iterations 
              << " iterations, " << BenchmarkSettings::num_allocations 
              << " allocations per iteration\n";

    GrowthMonotonicResource arena(4 * 1024 * 1024, 32ULL * 1024 * 1024 * 1024);
    std::pmr::memory_resource* default_alloc = std::pmr::new_delete_resource();

    std::cout << "\nTesting small allocations (" << BenchmarkSettings::small_alloc_size << " bytes):\n";
    measure_allocation_time("GrowthMonotonicResource", BenchmarkSettings::small_alloc_size,
        [&](std::size_t size) { return arena.allocate(size); },
        [&](void*, std::size_t) {}
    );
    arena.release(); // Reset arena after test
    measure_allocation_time("new_delete_resource", BenchmarkSettings::small_alloc_size,
        [&](std::size_t size) { return default_alloc->allocate(size); },
        [&](void* ptr, std::size_t size) { default_alloc->deallocate(ptr, size); }
    );
    {
        GrowthMonotonicResource release_arena(4 * 1024 * 1024, 32ULL * 1024 * 1024 * 1024);
        measure_release_time(release_arena, BenchmarkSettings::small_alloc_size);
    }

    std::cout << "\nTesting large allocations (" << BenchmarkSettings::large_alloc_size << " bytes):\n";
    measure_allocation_time("GrowthMonotonicResource", BenchmarkSettings::large_alloc_size,
        [&](std::size_t size) { return arena.allocate(size); },
        [&](void*, std::size_t) {}
    );
    arena.release(); // Reset arena after test
    measure_allocation_time("new_delete_resource", BenchmarkSettings::large_alloc_size,
        [&](std::size_t size) { return default_alloc->allocate(size); },
        [&](void* ptr, std::size_t size) { default_alloc->deallocate(ptr, size); }
    );
    measure_release_time(arena, BenchmarkSettings::large_alloc_size);

    std::cout << "\nTesting random-sized allocations (16-1024 bytes):\n";
    measure_allocation_time("GrowthMonotonicResource (random)", 0,
        [&](std::size_t size) { return arena.allocate(size); },
        [&](void*, std::size_t) {}
    );
    arena.release(); // Reset arena after test
    measure_allocation_time("new_delete_resource (random)", 0,
        [&](std::size_t size) { return default_alloc->allocate(size); },
        [&](void* ptr, std::size_t size) { default_alloc->deallocate(ptr, size); }
    );

    std::cout << "\nTesting multithreaded allocations:\n";
    measure_multithreaded_allocation(BenchmarkSettings::num_threads, BenchmarkSettings::small_alloc_size);
    measure_multithreaded_allocation(BenchmarkSettings::num_threads, 0);
}

int main() {
    try {
        std::cout << "Kicking off the memory allocator benchmark...\n";
        run_benchmarks();
        std::cout << "\nAll done! No crashes, hopefully some useful numbers.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Oops, something broke: " << e.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "Yikes, an unknown error happened!\n";
        return 1;
    }
}
