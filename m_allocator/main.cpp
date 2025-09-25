#include "growth_monotonic_resource.hpp"
#include <memory_resource>
#include <unordered_map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <iostream>
#include <mutex>
#include <random>
#include <chrono>
#include <exception>

namespace {
    // Configuration struct for tunable parameters
    struct Config {
        static constexpr std::size_t initial_chunk_size = 2 * 1024 * 1024; // 2MB
        static constexpr std::size_t max_capacity = 32ULL * 1024 * 1024 * 1024; // 32GB
        static constexpr std::size_t temp_data_reserve = 2048;
        static constexpr std::size_t hot_cache_max_size = 1000;
        static constexpr int base_num_items = 1500;
        static constexpr int num_items_variation = 1000;
        static constexpr int requests_per_thread = 150;
        static constexpr int stats_interval = 100;
    };

    // Thread-local storage
    thread_local std::pmr::unsynchronized_pool_resource persistent_pool;
    thread_local GrowthMonotonicResource request_arena{
        Config::initial_chunk_size,
        Config::max_capacity
    };

    // Thread-safe console output
    std::mutex console_mutex;

    // Random number generator for workload variation
    thread_local std::mt19937 rng{std::random_device{}()};

    // Helper to build strings efficiently
    std::pmr::string make_key_string(int request_id, int item_id, std::pmr::memory_resource* mr) {
        std::pmr::string result(mr);
        result.reserve(32); // Preallocate reasonable size
        result = "request_";
        result += std::to_string(request_id);
        result += "_item_";
        result += std::to_string(item_id);
        return result;
    }
    
    std::pmr::string make_value_string(int item_id, std::string_view prefix, std::pmr::memory_resource* mr) {
        std::pmr::string result(mr);
        result.reserve(32);
        result = prefix;
        result += "_";
        result += std::to_string(item_id);
        result += "_data";
        return result;
    }
}

/**
 * Simulates handling a single request with lots of temporary allocations.
 */
void process_single_request(int request_id, int thread_id) {
    try {
        std::pmr::unordered_map<std::pmr::string, std::pmr::string> temp_data{&request_arena};
        temp_data.reserve(Config::temp_data_reserve);
        
        // Randomize number of items for realistic variation
        std::uniform_int_distribution<int> dist(0, Config::num_items_variation);
        const int num_items = Config::base_num_items + dist(rng);
        
        for (int i = 0; i < num_items; ++i) {
            auto key = make_key_string(request_id, i, &request_arena);
            auto value = make_value_string(i, "temp_value", &request_arena);
            temp_data.emplace(std::move(key), std::move(value));
        }
        
        int processed_count = 0;
        for (const auto& [key, value] : temp_data) {
            if (key.find(std::string_view("_1")) != std::string::npos) {
                ++processed_count;
            }
        }
        
        thread_local std::pmr::unordered_map<std::pmr::string, int> hot_cache{&persistent_pool};
        if (hot_cache.size() >= Config::hot_cache_max_size) {
            hot_cache.clear(); // Evict all entries to prevent unbounded growth
        }
        
        if (request_id % 10 == 0) {
            for (int i = 0; i < 5; ++i) {
                std::pmr::string cache_key(&persistent_pool);
                cache_key.reserve(32);
                cache_key = "hot_item_";
                cache_key += std::to_string(thread_id);
                cache_key += "_";
                cache_key += std::to_string(request_id);
                cache_key += "_";
                cache_key += std::to_string(i);
                hot_cache.emplace(std::move(cache_key), processed_count + i);
            }
        }
        
        if (request_id % Config::stats_interval == 0) {
            std::lock_guard<std::mutex> lock(console_mutex);
            std::cout << "[Thread " << thread_id << "] Request " << request_id 
                      << ": processed " << processed_count << " items, "
                      << "arena used: " << request_arena.bytes_used() / 1024 << "KB, "
                      << "chunks: " << request_arena.chunk_count() << '\n';
        }
        
    } catch (const std::bad_alloc& e) {
        std::lock_guard<std::mutex> lock(console_mutex);
        std::cerr << "[Thread " << thread_id << "] Memory allocation failed in request " 
                  << request_id << ": " << e.what() << '\n';
        throw;
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lock(console_mutex);
        std::cerr << "[Thread " << thread_id << "] Error in request " << request_id 
                  << ": " << e.what() << '\n';
        throw;
    }
    
    request_arena.release();
}

/**
 * Worker thread function - processes a batch of requests.
 */
void worker_thread(int thread_id, int start_request, int num_requests) {
    try {
        {
            std::lock_guard<std::mutex> lock(console_mutex);
            std::cout << "[Thread " << thread_id << "] Starting, will process " 
                      << num_requests << " requests starting from " << start_request << '\n';
        }
        
        auto start_time = std::chrono::high_resolution_clock::now();
        
        for (int i = 0; i < num_requests; ++i) {
            process_single_request(start_request + i, thread_id);
        }
        
        auto end_time = std::chrono::high_resolution_clock::now();
        auto duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time).count();
        
        {
            std::lock_guard<std::mutex> lock(console_mutex);
            std::cout << "[Thread " << thread_id << "] Completed " << num_requests 
                      << " requests in " << duration_ms << "ms"
                      << " (avg: " << static_cast<double>(duration_ms) / num_requests << "ms per request)\n";
        }
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lock(console_mutex);
        std::cerr << "[Thread " << thread_id << "] Fatal error: " << e.what() << '\n';
        throw; // Propagate to main
    }
}

int main() {
    try {
        std::cout << "Starting memory arena performance test...\n";
        
        const unsigned int max_threads = std::thread::hardware_concurrency();
        const int num_threads = std::min(8u, std::max(2u, max_threads));
        const int requests_per_thread = Config::requests_per_thread;
        
        {
            std::lock_guard<std::mutex> lock(console_mutex);
            std::cout << "Using " << num_threads << " threads, " 
                      << requests_per_thread << " requests per thread\n";
        }
        
        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        
        auto start_time = std::chrono::high_resolution_clock::now();
        
        // Launch worker threads and track exceptions
        std::vector<std::exception_ptr> exceptions;
        for (int t = 0; t < num_threads; ++t) {
            try {
                int start_request_id = t * 1000;
                threads.emplace_back(worker_thread, t, start_request_id, requests_per_thread);
            } catch (...) {
                exceptions.push_back(std::current_exception());
            }
        }
        
        // Wait for threads and collect exceptions
        for (auto& thread : threads) {
            try {
                thread.join();
            } catch (...) {
                exceptions.push_back(std::current_exception());
            }
        }
        
        // Rethrow first exception if any
        if (!exceptions.empty()) {
            std::rethrow_exception(exceptions.front());
        }
        
        auto end_time = std::chrono::high_resolution_clock::now();
        auto total_duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time).count();
        int total_requests = num_threads * requests_per_thread;
        
        {
            std::lock_guard<std::mutex> lock(console_mutex);
            std::cout << "\n=== Test Results ===\n";
            std::cout << "Total requests processed: " << total_requests << '\n';
            std::cout << "Total time: " << total_duration << "ms\n";
            std::cout << "Average throughput: " << (total_requests * 1000.0) / total_duration << " requests/sec\n";
            std::cout << "Test completed successfully!\n";
        }
        
        return 0;
        
    } catch (const std::exception& e) {
        std::cerr << "Fatal error in main: " << e.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "Unknown fatal error in main\n";
        return 1;
    }
}