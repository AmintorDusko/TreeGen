#pragma once
/**
 * @file treegen.hpp
 * @brief Unlabeled rooted tree generator with exactly N nodes and at most M leaves.
 *
 * Primary entry point: treegen::TreeGenerator.
 *
 * The generator builds a catalog of interned subtree nodes, then enumerates all unlabeled rooted
 * trees with exactly N nodes and at most M leaves. Children are unordered (multiset) and duplicates
 * are removed up to permutation.
 */

// ------------------------------------------------------------
// Key idea:
//   We intern all subtrees of sizes 1..N-1 (hash-consing).
//   At size N we *emit* canonical root representations rather than intern them.
// Canonicalization-by-construction (important):
//   We iterate over partitions of (N-1) giving child subtree sizes in non-increasing order.
//   The only remaining permutation symmetry is inside runs of equal sizes.
//   We enforce: within equal-size runs, chosen IDs are nondecreasing.
// Parallelism:
//   - Catalog build (sizes < N): sequential by size, parallel within each size.
//   - Enumeration (size == N): parallel by partition and by safe prefix/range chunking.
// ------------------------------------------------------------

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <ostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hash_utils.hpp"
#include "writer.hpp"

namespace treegen {

/** @brief Callback policies. */
enum class CallbackPolicy { Serialized, Concurrent };

// ------------------------------------------------------------
// Concepts:
//  *
//  * CallbackConcept: function type that can be called as a callback.
// ------------------------------------------------------------

/** @brief Root callback signature used by TreeGenerator::enumerate_parallel(). */
template <typename Func>
concept CallbackConcept =
    std::invocable<Func, std::span<const int>> &&
    std::convertible_to<std::invoke_result_t<Func, std::span<const int>>, bool>;

// ============================================================
// ThreadPool
// ============================================================

/**
 * @brief Minimal shared-queue fixed-size thread pool.
 * Used for parallelizing catalog construction and enumeration.
 */
class ThreadPool {
  public:
    explicit ThreadPool(int thread_count) : shutdown_requested_(false) {
        if (thread_count <= 0) {
            thread_count = 1;
        }
        worker_threads_.reserve(static_cast<std::size_t>(thread_count));
        for (int i = 0; i < thread_count; ++i) {
            worker_threads_.emplace_back([this] { worker_loop(); });
        }
    }

    ~ThreadPool() {
        shutdown();
    }

    // Enqueue a task (callable with no args).
    void enqueue(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lock(pool_mutex_);
            if (shutdown_requested_) {
                throw std::runtime_error("ThreadPool: enqueue after shutdown");
            }
            task_queue_.push_back(std::move(task));
        }
        cv_task_available_.notify_one();
    }

    // Wait until all tasks are done and no workers are active.
    void wait_for_idle() {
        std::unique_lock<std::mutex> lock(pool_mutex_);
        cv_all_tasks_completed_.wait(
            lock, [&] { return task_queue_.empty() && active_worker_count_ == 0; });
    }

    // Stop workers and join threads.
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(pool_mutex_);
            if (shutdown_requested_) {
                return;
            }
            shutdown_requested_ = true;
        }
        cv_task_available_.notify_all();
        for (auto& thread : worker_threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        worker_threads_.clear();
    }

  private:
    void worker_loop() {
        for (;;) {
            std::function<void()> task;

            {
                std::unique_lock<std::mutex> lock(pool_mutex_);
                cv_task_available_.wait(
                    lock, [&] { return shutdown_requested_ || !task_queue_.empty(); });

                if (shutdown_requested_ && task_queue_.empty()) {
                    return;
                }

                task = std::move(task_queue_.front());
                task_queue_.pop_front();
                ++active_worker_count_;
            }

            task();

            {
                std::lock_guard<std::mutex> lock(pool_mutex_);
                --active_worker_count_;
                if (task_queue_.empty() && active_worker_count_ == 0) {
                    cv_all_tasks_completed_.notify_all();
                }
            }
        }
    }

    std::mutex pool_mutex_;
    std::condition_variable cv_task_available_;
    std::condition_variable cv_all_tasks_completed_;
    std::deque<std::function<void()>> task_queue_;
    std::vector<std::thread> worker_threads_;
    int active_worker_count_ = 0;
    bool shutdown_requested_;
};

/**
 * @brief Saturating multiplication.
 * Product of two numbers, saturated at the maximum value representable by dataT.
 * This avoids undefined behavior from signed integer overflow.
 *
 * @tparam dataT
 * @param first
 * @param second
 * @return dataT
 */
template <typename dataT = std::uint64_t>
auto saturating_multiply(dataT first, dataT second) -> dataT {
    const dataT maxv = std::numeric_limits<dataT>::max();
    if (first == 0 || second == 0) {
        return 0;
    }
    return (first > maxv / second) ? maxv : (first * second);
};

/**
 * @brief Generates unlabeled rooted trees with exactly N nodes and at most M leaves.
 *
 * The constructor builds the internal catalog.
 * Enumeration is performed via enumerate_parallel(), which takes a callback function.
 * Internal representation: each node is assigned an integer ID.
 * children_by_id_[id] stores the multiset of child IDs (sorted).
 * leaf_count_by_id_[id] stores number of leaves in that subtree.
 *
 * - total_nodes_N: exact total number of nodes in the final trees
 * - max_leaves_M:  maximum allowed number of leaves
 * - catalog_threads: number of threads used to build sizes 2..N-1
 */
class TreeGenerator {
  public:
    // Max prefix depth for explicit prefix tasks.
    // (We also range-chunk to avoid “1 task per root” explosions.)
    static constexpr int MaxSplitDepth = 8;
    static constexpr int reserve_size = 1U << 16;

    TreeGenerator(int total_nodes_N, int max_leaves_M, int threads = 1)
        : N_(total_nodes_N), M_(max_leaves_M), catalog_threads_(threads) {
        if (N_ <= 0) {
            throw std::runtime_error("N must be at least 1");
        }
        if (M_ < 0) {
            throw std::runtime_error("M must be non-negative");
        }

        intern_map_.reserve(reserve_size);

        interned_ids_by_size_.assign(N_ + 1, {});
        min_leaves_by_size_.assign(N_ + 1, std::numeric_limits<int>::max());

        // Intern leaf: size=1, no children.
        const int leaf_id = intern_node_threadsafe({});
        if (leaf_count_by_id_[leaf_id] <= M_) {
            interned_ids_by_size_[1].push_back(leaf_id);
            min_leaves_by_size_[1] = leaf_count_by_id_[leaf_id]; // should be 1
        }

        // Build catalogs for sizes 2..N-1 in increasing size order.
        // (We need smaller sizes ready before building bigger sizes.)
        if (N_ >= 3) {
            if (catalog_threads_ <= 0) {
                catalog_threads_ = 1;
            }
            ThreadPool pool(catalog_threads_);

            for (int subtree_size = 2; subtree_size <= N_ - 1; ++subtree_size) {
                build_catalog_for_size_parallel(subtree_size, pool, catalog_threads_);
            }

            pool.wait_for_idle();
        }
    }

    // Number of interned nodes (subtrees).
    std::size_t interned_node_count() const {
        return children_by_id_.size();
    }

    // Return children of interned subtree.
    std::span<const int> children_of(int interned_id) const {
        const auto& vector = children_by_id_.at(static_cast<std::size_t>(interned_id));
        return std::span<const int>(vector.data(), vector.size());
    }

    // Return leaf count of interned subtree.
    int leaf_count_of(int interned_id) const {
        return leaf_count_by_id_.at(static_cast<std::size_t>(interned_id));
    }

    int N() const {
        return N_;
    }
    int M() const {
        return M_;
    }

    /**
     * @brief Choose prefix depth for parallel enumeration.
     * Heuristic: choose prefix depth so product of branching factors is ~O(threads).
     * This is only an heuristic; enumerate_parallel also has safety caps and range-chunking.
     *
     * @param parts Array of child subtree sizes (non-increasing)
     * @param len Number of child subtree sizes
     * @param threads Number of threads
     */
    int choose_split_depth(const int* parts, int len, int threads) const {
        const int thread_count = threads;
        const std::uint64_t target_tasks = 64ULL * static_cast<std::uint64_t>(thread_count);

        std::uint64_t prod = 1;
        int depth = 0;
        const int dmax = std::min(len, MaxSplitDepth);

        for (; depth < dmax; ++depth) {
            const std::size_t interned_ids_size = interned_ids_by_size_[parts[depth]].size();
            if (interned_ids_size == 0) {
                break;
            }

            if (prod >= target_tasks) {
                break;
            }

            const std::uint64_t interned_ids_size_u = static_cast<std::uint64_t>(interned_ids_size);
            // Saturating multiply. Avoid overflow.
            prod = saturating_multiply(prod, interned_ids_size_u);
        }
        return depth;
    }

    /**
     * @brief Parallel enumeration of trees of exact size N_ (root + children sum to N).
     * We generate partitions of (N-1): parts[] = sizes of each child subtree, non-increasing.
     * For each partition, we run DFS over candidate subtree IDs for each size.
     * Canonical constraint: within equal-size runs, IDs must be nondecreasing.
     *
     * This function intentionally aggregates parallel enumeration in one place, such as,
     * orchestrates task splitting, worker threads, and callbacks.
     *
     * @tparam CallbackConcept Callback function type.
     * @param thread_count Number of threads to use for enumeration.
     * @param callback Callback function.
     * @param policy Callback policy.
     */
    template <CallbackConcept Callback>
    void enumerate_parallel(int thread_count, Callback&& callback,
                            CallbackPolicy policy = CallbackPolicy::Serialized) {
        if (thread_count <= 0) {
            thread_count = 1;
        }
        if (M_ == 0) {
            return;
        }

        // Early-stop shared flag: if any callback returns false.
        std::atomic<bool> stop{false};

        // Serialize callback if needed.
        std::mutex cb_mu;
        auto safe_invoke = [&](std::span<const int> ids) -> bool {
            // Lock only in serialized mode.
            std::unique_lock<std::mutex> lock(cb_mu, std::defer_lock); // defer_lock
            if (policy == CallbackPolicy::Serialized) {
                lock.lock();

                // Serialized mode: check stop flag while holding the lock.
                if (stop.load(std::memory_order_relaxed)) {
                    return false;
                }
            } else {
                // Concurrent mode: best-effort check.
                if (stop.load(std::memory_order_relaxed)) {
                    return false;
                }
            }

            const bool safe = callback(ids);
            if (!safe) {
                stop.store(true, std::memory_order_relaxed);
            }
            return safe;
        };

        // N==1: only the leaf (if allowed).
        if (N_ == 1) {
            if (!interned_ids_by_size_[1].empty() && M_ >= 1) {
                std::span<const int> empty{};
                safe_invoke(empty);
            }
            return;
        }

        // Build partitions of integer (N-1).
        std::vector<PartitionView> partitions;
        std::vector<int> partition_pool;
        build_partitions_of_integer(N_ - 1, partitions, partition_pool);

        ThreadPool pool(thread_count);

        // Run the DFS for a given partition, optionally with a fixed prefix
        // chosen[0..prefix_len-1].
        auto run_partition = [&](std::size_t partition_index,
                                 const std::array<int, MaxSplitDepth>& prefix, int prefix_len) {
            if (stop.load(std::memory_order_relaxed)) {
                return;
            }

            const PartitionView& partition_view = partitions[partition_index];
            const int* parts = partition_pool.data() + partition_view.offset;
            const int len = partition_view.length;

            // Root has len children => at least len leaves.
            if (len > M_) {
                return;
            }

            // chosen holds the interned IDs for each child position.
            std::vector<int> chosen(static_cast<std::size_t>(len), -1);

            for (int i = 0; i < prefix_len; ++i) {
                chosen[static_cast<std::size_t>(i)] = prefix[i];
            }

            // Continue DFS with canonical constraints.
            (void)dfs_emit_canonical_by_construction(parts, len, chosen, safe_invoke, prefix_len,
                                                     stop);
        };

        // Minimum-leaves prune: quick reject if even the minimum possible leaves > M_.
        auto partition_min_leaves_ok = [&](const int* parts, int len) -> bool {
            int min_sum = 0;
            for (int j = 0; j < len; ++j) {
                const int subtree_size = parts[j];
                const int min_leaves = min_leaves_by_size_[subtree_size];
                if (min_leaves == std::numeric_limits<int>::max()) {
                    return false;
                }
                min_sum += min_leaves;
                if (min_sum > M_) {
                    return false;
                }
            }
            return true;
        };

        // ----------------------------------------------------
        // Enqueue tasks for each partition.
        // Critical performance rule:
        //   NEVER create 1 task per emitted tree (enqueue bottleneck).
        //
        // We use range chunking when len==1 or split==1.
        // We cap explicit prefix tasks for split>=2.
        // ----------------------------------------------------
        for (std::size_t part_index = 0; part_index < partitions.size(); ++part_index) {
            if (stop.load(std::memory_order_relaxed)) {
                break;
            }

            const PartitionView& partition_view = partitions[part_index];
            const int* parts = partition_pool.data() + partition_view.offset;
            const int len = partition_view.length;

            // Prune: root has len children => at least len leaves.
            if (len > M_) {
                continue;
            }

            // Secondary prune: sum of minimum leaves per child size.
            if (!partition_min_leaves_ok(parts, len)) {
                continue;
            }

            //   len == 1 (partition [N-1]):
            //   Root has exactly one child of size N-1.
            //   If we create 1 task per candidate subtree ID, the number of tasks can explode.
            //   To avoid that, we range-chunk the candidate array into ~O(threads) tasks.
            if (len == 1) {
                const auto& cand = interned_ids_by_size_[parts[0]];
                const std::size_t total = cand.size();
                if (total == 0) {
                    continue;
                }

                const std::size_t desired_tasks =
                    std::max<std::size_t>(1, static_cast<std::size_t>(8 * thread_count));
                const std::size_t chunk = (total + desired_tasks - 1) / desired_tasks;

                for (std::size_t begin = 0; begin < total; begin += chunk) {
                    const std::size_t end = std::min(begin + chunk, total); // so end <= total

                    pool.enqueue([=, &cand, &safe_invoke, &stop, this] {
                        std::vector<int> one(1);
                        for (std::size_t i = begin; i < end; ++i) {
                            if (stop.load(std::memory_order_relaxed)) {
                                return;
                            }

                            const int cand_id = cand[i];
                            const int leaves = leaf_count_by_id_[cand_id];
                            if (leaves > M_) {
                                continue;
                            }

                            one[0] = cand_id;
                            if (!safe_invoke(std::span<const int>(one.data(), 1))) {
                                return;
                            }
                        }
                    });
                }

                continue;
            }

            // Conservative split depth: len >= 2
            int split = std::min(len, choose_split_depth(parts, len, thread_count));
            split = std::min(split, MaxSplitDepth);
            if (len == 2) {
                split = std::min(split, 1);
            }

            // split <= 0: one task per partition.
            if (split <= 0) {
                std::array<int, MaxSplitDepth> empty{};
                pool.enqueue([=, &run_partition] { run_partition(part_index, empty, 0); });
                continue;
            }

            // If split == 1: DO NOT create one task per first-child candidate.
            // Range-chunk the first slot’s candidate list instead.
            if (split == 1) {
                const auto& first_cand = interned_ids_by_size_[parts[0]];
                const std::size_t total = first_cand.size();
                if (total == 0) {
                    continue;
                }

                const std::size_t desired_tasks =
                    std::max<std::size_t>(1, static_cast<std::size_t>(8 * thread_count));
                const std::size_t chunk = (total + desired_tasks - 1) / desired_tasks;

                for (std::size_t begin = 0; begin < total; begin += chunk) {
                    const std::size_t end = std::min(begin + chunk, total); // so end <= total

                    pool.enqueue([=, &first_cand, &run_partition, &stop, this] {
                        std::array<int, MaxSplitDepth> prefix{};
                        prefix.fill(-1);

                        for (std::size_t i = begin; i < end; ++i) {
                            if (stop.load(std::memory_order_relaxed)) {
                                return;
                            }

                            const int cand_id = first_cand[i];
                            if (leaf_count_by_id_[cand_id] > M_) {
                                continue;
                            }

                            prefix[0] = cand_id;
                            run_partition(part_index, prefix, 1);
                        }
                    });
                }

                continue;
            }

            // If split >= 2:
            // Estimate number of explicit prefix combinations.
            // If it is too large, fall back to split==1 range chunking.
            {
                const std::uint64_t max_prefix_tasks =
                    32ULL * static_cast<std::uint64_t>(thread_count);

                std::uint64_t estimated_prefix_tasks = 1;

                for (int depth = 0; depth < split; ++depth) {
                    const std::size_t num_candidates = interned_ids_by_size_[parts[depth]].size();
                    estimated_prefix_tasks = saturating_multiply(
                        estimated_prefix_tasks, static_cast<std::uint64_t>(num_candidates));
                    if (estimated_prefix_tasks > max_prefix_tasks) {
                        break;
                    }
                }

                if (estimated_prefix_tasks > max_prefix_tasks) {
                    // fallback to split==1 range chunking
                    const auto& first_cand = interned_ids_by_size_[parts[0]];
                    const std::size_t total = first_cand.size();
                    if (total == 0) {
                        continue;
                    }

                    const std::size_t desired_tasks =
                        std::max<std::size_t>(1, static_cast<std::size_t>(8 * thread_count));
                    const std::size_t chunk = (total + desired_tasks - 1) / desired_tasks;

                    for (std::size_t begin = 0; begin < total; begin += chunk) {
                        const std::size_t end = std::min(begin + chunk, total);

                        pool.enqueue([=, &first_cand, &run_partition, &stop, this] {
                            std::array<int, MaxSplitDepth> prefix{};
                            prefix.fill(-1);

                            for (std::size_t i = begin; i < end; ++i) {
                                if (stop.load(std::memory_order_relaxed)) {
                                    return;
                                }

                                const int cand_id = first_cand[i];
                                if (leaf_count_by_id_[cand_id] > M_) {
                                    continue;
                                }

                                prefix[0] = cand_id;
                                run_partition(part_index, prefix, 1);
                            }
                        });
                    }

                    continue;
                }
            }

            // Explicit prefix task generation for split >= 2.
            std::array<int, MaxSplitDepth> prefix{};
            prefix.fill(-1);

            struct PrefixFrame {
                int pos;
                const std::vector<int>* cand;
                std::size_t idx;
                int leaf_sum_before;
                int min_id;
            };

            std::vector<PrefixFrame> frame_stack;
            frame_stack.reserve(static_cast<std::size_t>(split));

            {
                const auto& cand_0 = interned_ids_by_size_[parts[0]];
                frame_stack.push_back({0, &cand_0, 0, 0, std::numeric_limits<int>::min()});
            }

            while (!frame_stack.empty()) {
                if (stop.load(std::memory_order_relaxed)) {
                    break;
                }

                auto& frame = frame_stack.back();
                if (frame.idx >= frame.cand->size()) {
                    frame_stack.pop_back();
                    continue;
                }

                const int cand_id = (*frame.cand)[frame.idx++];
                if (cand_id < frame.min_id) {
                    continue;
                }

                const int new_leaf_sum = frame.leaf_sum_before + leaf_count_by_id_[cand_id];
                if (new_leaf_sum > M_) {
                    continue;
                }

                prefix[static_cast<std::size_t>(frame.pos)] = cand_id;

                if (frame.pos == split - 1) {
                    const auto captured_prefix = prefix;
                    pool.enqueue(
                        [=, &run_partition] { run_partition(part_index, captured_prefix, split); });
                    continue;
                }

                const int next_pos = frame.pos + 1;
                const auto& next_cand = interned_ids_by_size_[parts[next_pos]];

                int next_min_id = std::numeric_limits<int>::min();
                if (parts[next_pos] == parts[next_pos - 1]) {
                    next_min_id = prefix[static_cast<std::size_t>(next_pos - 1)];
                }

                std::size_t next_start = 0;
                if (next_min_id != std::numeric_limits<int>::min()) {
                    auto lower = std::lower_bound(next_cand.begin(), next_cand.end(), next_min_id);
                    next_start = static_cast<std::size_t>(lower - next_cand.begin());
                }

                frame_stack.push_back(
                    {next_pos, &next_cand, next_start, new_leaf_sum, next_min_id});
            }
        }

        pool.wait_for_idle();
    }

  private:
    // ========================================================
    // Interning data structures
    // ========================================================
    // View describing a partition stored in pool[].
    struct PartitionView {
        int offset;
        int length;
    };

    int N_;               // total number of nodes in the final trees
    int M_;               // maximum number of leaves in the final trees
    int catalog_threads_; // number of threads to use for catalog construction

    // Interning map: children vector -> interned id
    std::unordered_map<std::vector<int>, int, treegen::hash::ContainerHash<std::vector<int>>>
        intern_map_;

    // Interned node storage
    std::deque<std::vector<int>> children_by_id_;
    std::deque<int> leaf_count_by_id_;

    // For each subtree size s: list of interned IDs of that size (sorted, unique)
    std::vector<std::vector<int>> interned_ids_by_size_;

    // For pruning: minimal leaf count among subtrees of size s
    std::vector<int> min_leaves_by_size_;

    // Mutex for intern_node_threadsafe()
    std::mutex intern_mutex_;

    // Intern a node given its child IDs. Sorts children so unordered children map to same key.
    int intern_node_threadsafe(std::vector<int> child_ids) {
        std::sort(child_ids.begin(), child_ids.end());

        std::lock_guard<std::mutex> lock(intern_mutex_);

        auto it_search = intern_map_.find(child_ids);
        if (it_search != intern_map_.end()) {
            return it_search->second;
        }

        const int new_id = static_cast<int>(children_by_id_.size());
        intern_map_[child_ids] = new_id;

        children_by_id_.push_back(std::move(child_ids));

        // Leaf count: if no children => leaf. Otherwise sum of children leaf counts.
        int leaf_count = children_by_id_.back().empty() ? 1 : 0;
        for (int child : children_by_id_.back()) {
            leaf_count += leaf_count_by_id_[child];
        }
        leaf_count_by_id_.push_back(leaf_count);

        return new_id;
    }

    // ========================================================
    // Integer partitions generator (iterative)
    // ========================================================
    /**
     * @brief Generate all partitions of an integer.
     *
     * @tparam Visitor
     * @param part_size The size of the integer to partition.
     * @param visitor function pointer to visit(const std::span<const int>& part)
     */
    template <typename Visitor>
    void for_each_partition_of_integer(int part_size, Visitor&& visitor) const {
        // Convention: one partition of 0 = empty list.
        if (part_size == 0) {
            visitor(std::span<const int>{});
            return;
        }

        // Standard iterative partition generator producing non-increasing parts.
        std::vector<int> parts(static_cast<std::size_t>(part_size), 0);
        int part_index = 0;
        parts[0] = part_size;

        for (;;) {
            visitor(std::span<const int>(parts.data(), static_cast<std::size_t>(part_index + 1)));

            int remainder = 0;
            while (part_index >= 0 && parts[part_index] == 1) {
                remainder += 1;
                part_index -= 1;
            }
            if (part_index < 0) {
                return;
            }

            parts[part_index] -= 1;
            remainder += 1;

            while (remainder > parts[part_index]) {
                parts[part_index + 1] = parts[part_index];
                remainder -= parts[part_index];
                part_index += 1;
            }

            parts[part_index + 1] = remainder;
            part_index += 1;
        }
    }

    // Materialize all partitions into (partitions[], pool[]).
    void build_partitions_of_integer(int part_size, std::vector<PartitionView>& partitions,
                                     std::vector<int>& pool) const {
        partitions.clear();
        pool.clear();

        for_each_partition_of_integer(part_size, [&](std::span<const int> part) {
            partitions.push_back({static_cast<int>(pool.size()), static_cast<int>(part.size())});
            pool.insert(pool.end(), part.begin(), part.end());
        });
    }

    // ===========================================================
    // Catalog build: size subtree_size < N (parallel within each size)
    // ===========================================================
    /**
     * @brief Build the catalog for a subtree size.
     * @param subtree_size The size of the subtree to build the catalog for.
     * @param pool The thread pool to use for parallelization.
     * @param catalog_threads The number of threads to use for parallelization.
     */
    void build_catalog_for_size_parallel(int subtree_size, ThreadPool& pool, int catalog_threads) {
        std::vector<PartitionView> partitions;
        std::vector<int> partition_pool;
        build_partitions_of_integer(subtree_size - 1, partitions, partition_pool);

        // Per-thread local vectors to reduce contention.
        std::vector<std::vector<int>> local(static_cast<std::size_t>(catalog_threads));
        std::atomic<std::size_t> next{0};

        for (int tid = 0; tid < catalog_threads; ++tid) {
            pool.enqueue([&, tid] {
                auto& out = local[static_cast<std::size_t>(tid)];

                for (;;) {
                    const std::size_t idx = next.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= partitions.size()) {
                        break;
                    }

                    const PartitionView& part_view = partitions[idx];
                    const int* parts = partition_pool.data() + part_view.offset;
                    const int len = part_view.length;

                    // Root has len children => at least len leaves.
                    if (len > M_) {
                        continue;
                    }

                    std::vector<int> chosen(static_cast<std::size_t>(len), -1);

                    auto collect = [&](int root_id) -> bool {
                        out.push_back(root_id);
                        return true;
                    };

                    dfs_intern_canonical_by_construction(parts, len, chosen, collect);
                }
            });
        }

        pool.wait_for_idle();

        // Merge, sort, unique for determinism and canonical candidate ordering.
        std::vector<int> merged;
        for (auto& parts : local) {
            merged.insert(merged.end(), parts.begin(), parts.end());
        }
        std::sort(merged.begin(), merged.end());
        merged.erase(std::unique(merged.begin(), merged.end()), merged.end());

        interned_ids_by_size_[subtree_size] = std::move(merged);

        // Compute minimal leaf count for prune.
        int best = std::numeric_limits<int>::max();
        for (int node_id : interned_ids_by_size_[subtree_size]) {
            best = std::min(best, leaf_count_by_id_[node_id]);
        }
        min_leaves_by_size_[subtree_size] = best;
    }

    // ========================================================
    // DFS for interning roots (sizes < N), canonical-by-construction
    // ========================================================
    /**
     * @brief Intern nodes in canonical order, by construction.
     *
     * @param parts Array of child subtree sizes (non-increasing order).
     * @param len Number of child subtree sizes.
     * @param chosen Array of chosen child IDs (size >= len).
     * @param callback Callback function to call on each root.
     */
    template <class Callback>
    bool dfs_intern_canonical_by_construction(const int* parts, int len, std::vector<int>& chosen,
                                              Callback&& callback) {
        struct Frame {
            int pos;
            const std::vector<int>* cand;
            std::size_t idx;
            int leaf_sum_before;
            int min_id;
        };

        if (len <= 0) {
            return true;
        }

        std::vector<Frame> frame_stack;
        frame_stack.reserve(static_cast<std::size_t>(len));

        // pos 0: no ID ordering constraint.
        {
            const auto& child0 = interned_ids_by_size_[parts[0]];
            frame_stack.push_back({0, &child0, 0, 0, std::numeric_limits<int>::min()});
        }

        while (!frame_stack.empty()) {
            auto& frame = frame_stack.back();

            if (frame.idx >= frame.cand->size()) {
                frame_stack.pop_back();
                continue;
            }

            const int cand_id = (*frame.cand)[frame.idx++];
            if (cand_id < frame.min_id) {
                continue;
            }

            const int new_leaf_sum = frame.leaf_sum_before + leaf_count_by_id_[cand_id];
            if (new_leaf_sum > M_) {
                continue;
            }

            chosen[static_cast<std::size_t>(frame.pos)] = cand_id;

            if (frame.pos == len - 1) {
                // Intern node. intern_node_threadsafe will sort chosen internally for key.
                const int root_id = intern_node_threadsafe(chosen);
                if (leaf_count_by_id_[root_id] <= M_) {
                    if (!callback(root_id)) {
                        return false;
                    }
                }
                continue;
            }

            const int next_pos = frame.pos + 1;
            const auto& next_cand = interned_ids_by_size_[parts[next_pos]];

            // Canonical constraint for equal-size run:
            int next_min_id = std::numeric_limits<int>::min();
            if (parts[next_pos] == parts[next_pos - 1]) {
                next_min_id = chosen[static_cast<std::size_t>(next_pos - 1)];
            }

            std::size_t start = 0;
            if (next_min_id != std::numeric_limits<int>::min()) {
                auto lower = std::lower_bound(next_cand.begin(), next_cand.end(), next_min_id);
                start = static_cast<std::size_t>(lower - next_cand.begin());
            }

            frame_stack.push_back({next_pos, &next_cand, start, new_leaf_sum, next_min_id});
        }

        return true;
    }

    // ===============================================================
    // DFS for emitting canonical roots (size == N), by construction
    // ===============================================================
    /**
     * @brief Emits chosen[] directly (no sort, no copy), because chosen is already canonical.
     * Canonical constraint: within equal-size runs, enforce nondecreasing IDs.
     * @param parts Array of child subtree sizes (non-increasing order).
     * @param len Number of child subtree sizes.
     * @param chosen Array of chosen child IDs (size >= len).
     * @param emit Callback function to emit the root.
     * @param prefix_len Number of fixed prefix elements in chosen[].
     * @param stop Atomic bool to check for early exit.
     */
    template <class Emit>
    bool dfs_emit_canonical_by_construction(const int* parts, int len, std::vector<int>& chosen,
                                            Emit&& emit, int prefix_len, std::atomic<bool>& stop) {
        struct Frame {
            int pos;
            const std::vector<int>* cand;
            std::size_t idx;
            int leaf_sum_before;
            int min_id;
        };

        if (len <= 0) {
            std::span<const int> empty{};
            return emit(empty);
        }

        // Leaf sum from fixed prefix.
        int prefix_leaf_sum = 0;
        for (int p_ind = 0; p_ind < prefix_len; ++p_ind) {
            prefix_leaf_sum += leaf_count_by_id_[chosen[static_cast<std::size_t>(p_ind)]];
        }
        if (prefix_leaf_sum > M_) {
            return true;
        }

        // Prefix fully determines the root.
        if (prefix_len >= len) {
            return emit(std::span<const int>(chosen.data(), static_cast<std::size_t>(len)));
        }

        std::vector<Frame> frame_stack;
        frame_stack.reserve(static_cast<std::size_t>(len));

        // Start DFS at prefix_len (positions 0..prefix_len-1 are fixed).
        {
            const auto& child0 = interned_ids_by_size_[parts[prefix_len]];

            int min_id = std::numeric_limits<int>::min();
            if (prefix_len > 0 && parts[prefix_len] == parts[prefix_len - 1]) {
                min_id = chosen[static_cast<std::size_t>(prefix_len - 1)];
            }

            std::size_t start = 0;
            if (min_id != std::numeric_limits<int>::min()) {
                auto lower = std::lower_bound(child0.begin(), child0.end(), min_id);
                start = static_cast<std::size_t>(lower - child0.begin());
            }

            frame_stack.push_back({prefix_len, &child0, start, prefix_leaf_sum, min_id});
        }

        while (!frame_stack.empty()) {
            if (stop.load(std::memory_order_relaxed)) {
                return false;
            }

            auto& frame = frame_stack.back();

            if (frame.idx >= frame.cand->size()) {
                frame_stack.pop_back();
                continue;
            }

            const int cand_id = (*frame.cand)[frame.idx++];
            if (cand_id < frame.min_id) {
                continue;
            }

            const int new_leaf_sum = frame.leaf_sum_before + leaf_count_by_id_[cand_id];
            if (new_leaf_sum > M_) {
                continue;
            }

            chosen[static_cast<std::size_t>(frame.pos)] = cand_id;

            if (frame.pos == len - 1) {
                // chosen is already canonical => emit directly.
                if (!emit(std::span<const int>(chosen.data(), static_cast<std::size_t>(len)))) {
                    return false;
                }
                continue;
            }

            const int next_pos = frame.pos + 1;
            const auto& next_cand = interned_ids_by_size_[parts[next_pos]];

            int next_min_id = std::numeric_limits<int>::min();
            if (parts[next_pos] == parts[next_pos - 1]) {
                next_min_id = chosen[static_cast<std::size_t>(next_pos - 1)];
            }

            std::size_t start = 0;
            if (next_min_id != std::numeric_limits<int>::min()) {
                auto lower = std::lower_bound(next_cand.begin(), next_cand.end(), next_min_id);
                start = static_cast<std::size_t>(lower - next_cand.begin());
            }

            frame_stack.push_back({next_pos, &next_cand, start, new_leaf_sum, next_min_id});
        }

        return true;
    }
};

} // namespace treegen
