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
#include <concepts>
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
concept CallbackConcept = std::predicate<Func&, std::span<const std::size_t>>;

// ============================================================
// ThreadPool
// ============================================================

/**
 * @brief Minimal shared-queue fixed-size thread pool.
 * Used for parallelizing catalog construction and enumeration.
 */
class ThreadPool {
  public:
    explicit ThreadPool(std::size_t thread_count) : shutdown_requested_(false) {
        if (thread_count == 0U) {
            thread_count = 1U;
        }
        worker_threads_.reserve(thread_count);
        for (std::size_t i = 0U; i < thread_count; ++i) {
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
            lock, [&] { return task_queue_.empty() && active_worker_count_ == 0U; });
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
                if (task_queue_.empty() && active_worker_count_ == 0U) {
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
    std::size_t active_worker_count_ = 0U;
    bool shutdown_requested_ = false;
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
template <typename dataT = std::size_t>
auto saturating_multiply(dataT first, dataT second) -> dataT {
    const dataT maxv = std::numeric_limits<dataT>::max();
    if (first == 0U || second == 0U) {
        return 0U;
    }
    return (first > maxv / second) ? maxv : (first * second);
};

template <class Callback>
    requires CallbackConcept<Callback>
struct SafeInvoke {
    Callback& callback;
    CallbackPolicy policy;
    std::mutex& cb_mu;
    std::atomic<bool>& stop;

    /**
     * @brief Construct a new Safe Invoke object
     *
     * @param callback Callback function
     * @param policy Callback policy
     * @param cb_mu Mutex for serialized mode
     * @param stop Atomic bool to check for early exit
     */
    SafeInvoke(Callback& callback, CallbackPolicy policy, std::mutex& cb_mu,
               std::atomic<bool>& stop)
        : callback(callback), policy(policy), cb_mu(cb_mu), stop(stop) {}

    auto operator()(std::span<const std::size_t> ids) -> bool {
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

        const bool continue_ = callback(ids);
        if (!continue_) {
            stop.store(true, std::memory_order_relaxed);
        }
        return continue_;
    }
};

// ------------------------------------------------------------
// Helpers and Data structures
// ------------------------------------------------------------

// View describing a partition to be stored in pool[].
struct PartitionView {

    std::size_t offset;
    std::size_t length;
};

// A stack frame for the tree-building DFS.
struct TreeFrame {
    std::size_t pos;
    const std::vector<std::size_t>* cand;
    std::size_t idx;
    std::size_t leaf_sum_before;
};

template <class Callback>
    requires CallbackConcept<Callback>
struct PartitionTask {
    std::size_t M_;
    std::atomic<bool>& stop;
    const std::vector<PartitionView>& partitions;
    const std::vector<std::size_t>& partition_pool;
    SafeInvoke<Callback> safe_invoke;
    const std::deque<std::size_t>& leaf_count_by_id_;
    const std::vector<std::vector<std::size_t>>& interned_ids_by_size_;

    /**
     * @brief Construct a new Partition Task object
     *
     * @param MaxLeaves Maximum number of leaves
     * @param stop Atomic bool to check for early exit
     * @param partitions Vector of partition views
     * @param partition_pool Vector of partition pool
     * @param safe_invoke Safe invoke object
     * @param leaf_count_by_id_ Vector of leaf count by id
     * @param interned_ids_by_size_ Vector of interned ids by size
     */
    PartitionTask(std::size_t MaxLeaves, std::atomic<bool>& stop,
                  const std::vector<PartitionView>& partitions,
                  const std::vector<std::size_t>& partition_pool, SafeInvoke<Callback> safe_invoke,
                  const std::deque<std::size_t>& leaf_count_by_id_,
                  const std::vector<std::vector<std::size_t>>& interned_ids_by_size_)
        : M_(MaxLeaves), stop(stop), partitions(partitions), partition_pool(partition_pool),
          safe_invoke(safe_invoke), leaf_count_by_id_(leaf_count_by_id_),
          interned_ids_by_size_(interned_ids_by_size_) {}

    /**
     * @brief Emits chosen[] directly (no sort, no copy), because chosen is already canonical.
     * Canonical constraint: within equal-size runs, enforce nondecreasing IDs.
     * @param parts Array of child subtree sizes (non-increasing order).
     * @param len Number of child subtree sizes.
     * @param chosen Array of chosen child IDs (size >= len).
     * @param prefix_len Number of fixed prefix elements in chosen[].
     */
    bool dfs_emit_canonical_by_construction(const std::size_t* parts, std::size_t len,
                                            std::vector<std::size_t>& chosen,
                                            std::size_t prefix_len) {
        if (len == 0U) {
            std::span<const std::size_t> empty{};
            return safe_invoke(empty);
        }

        // Leaf sum from fixed prefix.
        std::size_t prefix_leaf_sum = 0U;
        for (std::size_t p_ind = 0U; p_ind < prefix_len; ++p_ind) {
            prefix_leaf_sum += leaf_count_by_id_[chosen[p_ind]];
        }
        if (prefix_leaf_sum > M_) {
            return true;
        }

        // Prefix fully determines the root.
        if (prefix_len >= len) {
            return safe_invoke(std::span<const std::size_t>(chosen.data(), len));
        }

        std::vector<TreeFrame> frame_stack;
        frame_stack.reserve(len);

        // Start DFS at prefix_len (positions 0..prefix_len-1 are fixed).
        {
            const auto& child0 = interned_ids_by_size_[parts[prefix_len]];

            std::size_t start = 0U;
            if (parts[prefix_len] == parts[prefix_len - 1U]) {
                const std::size_t next_min_id = chosen[prefix_len - 1U];
                auto lower = std::lower_bound(child0.begin(), child0.end(), next_min_id);
                start = static_cast<std::size_t>(lower - child0.begin());
            }

            frame_stack.push_back({prefix_len, &child0, start, prefix_leaf_sum});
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

            const std::size_t cand_id = (*frame.cand)[frame.idx++];

            const std::size_t new_leaf_sum = frame.leaf_sum_before + leaf_count_by_id_[cand_id];
            if (new_leaf_sum > M_) {
                continue;
            }

            chosen[frame.pos] = cand_id;

            if (frame.pos == len - 1U) {
                // chosen is already canonical => safe_invoke directly.
                if (!safe_invoke(std::span<const std::size_t>(chosen.data(), len))) {
                    return false;
                }
                continue;
            }

            const std::size_t next_pos = frame.pos + 1U;
            const auto& next_cand = interned_ids_by_size_[parts[next_pos]];

            std::size_t start = 0U;
            if (parts[next_pos] == parts[next_pos - 1U]) {
                const std::size_t next_min_id = chosen[next_pos - 1U];
                auto lower = std::lower_bound(next_cand.begin(), next_cand.end(), next_min_id);
                start = static_cast<std::size_t>(lower - next_cand.begin());
            }

            frame_stack.push_back({next_pos, &next_cand, start, new_leaf_sum});
        }

        return true;
    }

    /**
     * @brief Run the DFS for a given partition.
     *
     */
    void operator()(std::size_t partition_index, const std::span<const std::size_t>& prefix,
                    std::size_t prefix_len) {
        if (stop.load(std::memory_order_relaxed)) {
            return;
        }

        const PartitionView& partition_view = partitions[partition_index];
        const std::size_t* parts = partition_pool.data() + partition_view.offset;
        const std::size_t len = partition_view.length;

        // Root has len children => at least len leaves.
        if (len > M_) {
            return;
        }

        // chosen holds the interned IDs for each child position.
        std::vector<std::size_t> chosen(len);

        for (std::size_t i = 0U; i < prefix_len; ++i) {
            chosen[i] = prefix[i];
        }

        // Continue DFS with canonical constraints.
        dfs_emit_canonical_by_construction(parts, len, chosen, prefix_len);
    }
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
    static constexpr std::size_t MaxSplitDepth = 8U;
    static constexpr std::size_t reserve_size = 1U << 16U;

    TreeGenerator(std::size_t total_nodes_N, std::size_t max_leaves_M, std::size_t threads = 1U)
        : N_(total_nodes_N), M_(max_leaves_M), catalog_threads_(threads) {
        if (N_ == 0U) {
            throw std::runtime_error("N must be at least 1");
        }

        intern_map_.reserve(reserve_size);

        interned_ids_by_size_.assign(N_ + 1U, {});
        min_leaves_by_size_.assign(N_ + 1U, std::numeric_limits<std::size_t>::max());

        // Intern leaf: size=1, no children.
        const std::size_t leaf_id = intern_node_threadsafe({});
        if (leaf_count_by_id_[leaf_id] <= M_) {
            interned_ids_by_size_[1U].push_back(leaf_id);
            min_leaves_by_size_[1U] = leaf_count_by_id_[leaf_id]; // should be 1
        }

        // Build catalogs for sizes 2..N-1 in increasing size order.
        // (We need smaller sizes ready before building bigger sizes.)
        if (N_ >= 3U) {
            if (catalog_threads_ <= 0U) {
                catalog_threads_ = 1U;
            }
            ThreadPool pool(catalog_threads_);

            for (std::size_t subtree_size = 2U; subtree_size <= N_ - 1U; ++subtree_size) {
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
    std::span<const std::size_t> children_of(std::size_t interned_id) const {
        const auto& vector = children_by_id_.at(interned_id);
        return std::span<const std::size_t>(vector.data(), vector.size());
    }

    // Return leaf count of interned subtree.
    std::size_t leaf_count_of(std::size_t interned_id) const {
        return leaf_count_by_id_.at(interned_id);
    }

    std::size_t N() const {
        return N_;
    }
    std::size_t M() const {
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
    auto choose_split_depth(const std::size_t* parts, std::size_t len,
                            std::size_t threads) const -> std::size_t {
        static constexpr std::size_t split_target_multiplier = 64U;
        const std::size_t target_tasks = split_target_multiplier * threads;

        std::size_t prod = 1U;
        std::size_t depth = 0U;
        const std::size_t dmax = std::min(len, MaxSplitDepth);

        for (; depth < dmax; ++depth) {
            const std::size_t interned_ids_size = interned_ids_by_size_[parts[depth]].size();
            if (interned_ids_size == 0U) {
                break;
            }

            if (prod >= target_tasks) {
                break;
            }

            // Saturating multiply. Avoid overflow.
            prod = saturating_multiply(prod, interned_ids_size);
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
    template <class Callback>
        requires CallbackConcept<std::decay_t<Callback>>
    auto enumerate_parallel(std::size_t thread_count, Callback&& callback,
                            CallbackPolicy policy = CallbackPolicy::Serialized) -> void {
        if (thread_count <= 0U) {
            thread_count = 1U;
        }
        if (M_ == 0U) {
            return;
        }
        static constexpr std::size_t task_oversubscription = 8U;
        const std::size_t target_tasks = task_oversubscription * thread_count;

        // Early-stop shared flag: if any callback returns false.
        std::atomic<bool> stop{false};

        // Serialize callback if needed.
        std::mutex cb_mu;
        SafeInvoke<Callback> safe_invoke{callback, policy, cb_mu, stop};

        // N==1: only the leaf (if allowed).
        if (N_ == 1U) {
            if (!interned_ids_by_size_[1U].empty() && M_ >= 1U) {
                std::span<const std::size_t> empty{};
                safe_invoke(empty);
            }
            return;
        }

        // Build partitions of integer (N-1).
        std::vector<PartitionView> partitions;
        std::vector<std::size_t> partition_pool;
        build_partitions_of_integer(N_ - 1U, partitions, partition_pool);

        ThreadPool pool(thread_count);

        // Run the DFS for a given partition.
        PartitionTask<Callback> run_partition{M_,
                                              stop,
                                              partitions,
                                              partition_pool,
                                              safe_invoke,
                                              leaf_count_by_id_,
                                              interned_ids_by_size_};

        // Minimum-leaves prune: quick reject if even the minimum possible leaves > M_.
        auto partition_min_leaves_ok = [&](const std::size_t* parts, std::size_t len) -> bool {
            std::size_t min_sum = 0U;
            for (std::size_t j = 0U; j < len; ++j) {
                const std::size_t subtree_size = parts[j];
                const std::size_t min_leaves = min_leaves_by_size_[subtree_size];
                if (min_leaves == std::numeric_limits<std::size_t>::max()) {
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
        for (std::size_t part_index = 0U; part_index < partitions.size(); ++part_index) {
            if (stop.load(std::memory_order_relaxed)) {
                break;
            }

            const PartitionView& partition_view = partitions[part_index];
            const std::size_t* parts = partition_pool.data() + partition_view.offset;
            const std::size_t len = partition_view.length;

            // Prune: root has len children => at least len leaves.
            if (len > M_) {
                continue;
            }

            // Secondary prune: sum of minimum leaves per child size.
            if (!partition_min_leaves_ok(parts, len)) {
                continue;
            }

            //   len == 1 (partition [N-1U]):
            //   Root has exactly one child of size N-1.
            //   If we create 1 task per candidate subtree ID, the number of tasks can explode.
            //   To avoid that, we range-chunk the candidate array into ~O(threads) tasks.
            if (len == 1U) {
                const auto& cand = interned_ids_by_size_[parts[0]];
                const std::size_t total = cand.size();
                if (total == 0U) {
                    continue;
                }

                const std::size_t desired_tasks = std::max<std::size_t>(1U, target_tasks);
                const std::size_t chunk = (total + desired_tasks - 1U) / desired_tasks;

                for (std::size_t begin = 0U; begin < total; begin += chunk) {
                    const std::size_t end = std::min(begin + chunk, total); // so end <= total

                    pool.enqueue([=, &cand, &safe_invoke, &stop, this] {
                        std::vector<std::size_t> one(1U);
                        for (std::size_t i = begin; i < end; ++i) {
                            if (stop.load(std::memory_order_relaxed)) {
                                return;
                            }

                            const std::size_t cand_id = cand[i];
                            const std::size_t leaves = leaf_count_by_id_[cand_id];
                            if (leaves > M_) {
                                continue;
                            }

                            one[0] = cand_id;
                            if (!safe_invoke(std::span<const std::size_t>(one.data(), 1))) {
                                return;
                            }
                        }
                    });
                }

                continue;
            }

            // Conservative split depth: len >= 2
            std::size_t split =
                std::min({len, choose_split_depth(parts, len, thread_count), MaxSplitDepth});
            if (len == 2U) {
                split = std::min(split, std::size_t{1U});
            }

            // split == 0: one task per partition.
            if (split == 0U) {
                std::array<std::size_t, MaxSplitDepth> empty{};
                pool.enqueue([=, &run_partition] { run_partition(part_index, empty, 0U); });
                continue;
            }

            // If split == 1: DO NOT create one task per first-child candidate.
            // Range-chunk the first slot’s candidate list instead.
            if (split == 1U) {
                const auto& first_cand = interned_ids_by_size_[parts[0]];
                const std::size_t total = first_cand.size();
                if (total == 0U) {
                    continue;
                }

                const std::size_t desired_tasks = std::max<std::size_t>(1U, target_tasks);
                const std::size_t chunk = (total + desired_tasks - 1U) / desired_tasks;

                for (std::size_t begin = 0U; begin < total; begin += chunk) {
                    const std::size_t end = std::min(begin + chunk, total); // so end <= total

                    pool.enqueue([=, &first_cand, &run_partition, &stop, this] {
                        std::array<std::size_t, MaxSplitDepth> prefix{};

                        for (std::size_t i = begin; i < end; ++i) {
                            if (stop.load(std::memory_order_relaxed)) {
                                return;
                            }

                            const std::size_t cand_id = first_cand[i];
                            if (leaf_count_by_id_[cand_id] > M_) {
                                continue;
                            }

                            prefix[0] = cand_id;
                            run_partition(part_index, prefix, 1U);
                        }
                    });
                }

                continue;
            }

            // If split >= 2:
            // Estimate number of explicit prefix combinations.
            // If it is too large, fall back to split==1 range chunking.
            {
                static constexpr std::size_t max_prefix_multiplier = 32U;
                const std::size_t max_prefix_tasks = max_prefix_multiplier * thread_count;

                std::size_t estimated_prefix_tasks = 1U;

                for (std::size_t depth = 0U; depth < split; ++depth) {
                    const std::size_t num_candidates = interned_ids_by_size_[parts[depth]].size();
                    estimated_prefix_tasks =
                        saturating_multiply(estimated_prefix_tasks, num_candidates);
                    if (estimated_prefix_tasks > max_prefix_tasks) {
                        break;
                    }
                }

                if (estimated_prefix_tasks > max_prefix_tasks) {
                    // fallback to split==1 range chunking
                    const auto& first_cand = interned_ids_by_size_[parts[0]];
                    const std::size_t total = first_cand.size();
                    if (total == 0U) {
                        continue;
                    }

                    const std::size_t desired_tasks = std::max<std::size_t>(1U, target_tasks);
                    const std::size_t chunk = (total + desired_tasks - 1U) / desired_tasks;

                    for (std::size_t begin = 0U; begin < total; begin += chunk) {
                        const std::size_t end = std::min(begin + chunk, total);

                        pool.enqueue([=, &first_cand, &run_partition, &stop, this] {
                            std::array<std::size_t, MaxSplitDepth> prefix{};

                            for (std::size_t i = begin; i < end; ++i) {
                                if (stop.load(std::memory_order_relaxed)) {
                                    return;
                                }

                                const std::size_t cand_id = first_cand[i];
                                if (leaf_count_by_id_[cand_id] > M_) {
                                    continue;
                                }

                                prefix[0] = cand_id;
                                run_partition(part_index, prefix, 1U);
                            }
                        });
                    }

                    continue;
                }
            }

            // Explicit prefix task generation for split >= 2.
            std::array<std::size_t, MaxSplitDepth> prefix{};

            std::vector<TreeFrame> frame_stack;
            frame_stack.reserve(split);

            {
                const auto& cand_0 = interned_ids_by_size_[parts[0]];
                frame_stack.push_back({0U, &cand_0, 0U, 0U});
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

                const std::size_t cand_id = (*frame.cand)[frame.idx++];

                const std::size_t new_leaf_sum = frame.leaf_sum_before + leaf_count_by_id_[cand_id];
                if (new_leaf_sum > M_) {
                    continue;
                }

                prefix[frame.pos] = cand_id;

                if (frame.pos == split - 1U) {
                    const auto captured_prefix = prefix;
                    pool.enqueue(
                        [=, &run_partition] { run_partition(part_index, captured_prefix, split); });
                    continue;
                }

                const std::size_t next_pos = frame.pos + 1U;
                const auto& next_cand = interned_ids_by_size_[parts[next_pos]];

                std::size_t next_start = 0U;
                if (parts[next_pos] == parts[next_pos - 1U]) {
                    const std::size_t next_min_id = prefix[next_pos - 1U];
                    auto lower = std::lower_bound(next_cand.begin(), next_cand.end(), next_min_id);
                    next_start = static_cast<std::size_t>(lower - next_cand.begin());
                }

                frame_stack.push_back({next_pos, &next_cand, next_start, new_leaf_sum});
            }
        }

        pool.wait_for_idle();
    }

  private:
    // ========================================================
    // Interning data structures
    // ========================================================

    std::size_t N_;               // total number of nodes in the final trees
    std::size_t M_;               // maximum number of leaves in the final trees
    std::size_t catalog_threads_; // number of threads to use for catalog construction

    // Interning map: children vector -> interned id
    std::unordered_map<std::vector<std::size_t>, std::size_t,
                       treegen::hash::ContainerHash<std::vector<std::size_t>>>
        intern_map_;

    // Interned node storage
    std::deque<std::vector<std::size_t>> children_by_id_;
    std::deque<std::size_t> leaf_count_by_id_;

    // For each subtree size s: list of interned IDs of that size (sorted, unique)
    std::vector<std::vector<std::size_t>> interned_ids_by_size_;

    // For pruning: minimal leaf count among subtrees of size s
    std::vector<std::size_t> min_leaves_by_size_;

    // Mutex for intern_node_threadsafe()
    std::mutex intern_mutex_;

    // Intern a node given its child IDs. Sorts children so unordered children map to same key.
    std::size_t intern_node_threadsafe(std::vector<std::size_t> child_ids) {
        std::sort(child_ids.begin(), child_ids.end());

        std::lock_guard<std::mutex> lock(intern_mutex_);

        auto it_search = intern_map_.find(child_ids);
        if (it_search != intern_map_.end()) {
            return it_search->second;
        }

        const std::size_t new_id = children_by_id_.size();
        intern_map_[child_ids] = new_id;

        children_by_id_.push_back(std::move(child_ids));

        // Leaf count: if no children => leaf. Otherwise sum of children leaf counts.
        std::size_t leaf_count = children_by_id_.back().empty() ? 1U : 0U;
        for (std::size_t child : children_by_id_.back()) {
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
     * @param visitor function pointer to visit(const std::span<const std::size_t>& part)
     */
    template <typename Visitor>
    void for_each_partition_of_integer(std::size_t part_size, Visitor&& visitor) const {
        // Convention: one partition of 0 = empty list.
        if (part_size == 0U) {
            visitor(std::span<const std::size_t>{});
            return;
        }

        // Standard iterative partition generator producing non-increasing parts.

        // Working buffer: at most part_size parts (all 1s).
        std::vector<std::size_t> parts(part_size, 0U);

        // parts[0..(parts_used-1)] is the current partition (non-increasing),
        // and parts_used is the number of parts in the current partition (in use).
        std::size_t parts_used = 1U;
        parts[0] = part_size;

        for (;;) {
            visitor(std::span<const std::size_t>(parts.data(), parts_used));

            // find the rightmost element > 1, accumulating remainder from trailing 1s.
            std::size_t remainder = 0U;
            while (parts_used > 0U && parts[parts_used - 1U] == 1) {
                ++remainder;
                --parts_used;
            }
            // if we are at the first part and it is 1, we are done.
            if (parts_used == 0U) {
                return;
            }

            // decrease the rightmost part by 1, and add the 1 to the remainder.
            --parts[parts_used - 1U];
            ++remainder;

            // distribute the remainder to keep the parts non-increasing.

            while (remainder > parts[parts_used - 1U]) {
                parts[parts_used] = parts[parts_used - 1U];
                remainder -= parts[parts_used];
                ++parts_used;
            }
            parts[parts_used++] = remainder;
        }
    }

    // Materialize all partitions into (partitions[], pool[]).
    void build_partitions_of_integer(std::size_t part_size, std::vector<PartitionView>& partitions,
                                     std::vector<std::size_t>& pool) const {
        partitions.clear();
        pool.clear();

        for_each_partition_of_integer(part_size, [&](std::span<const std::size_t> part) {
            partitions.push_back({pool.size(), part.size()});
            pool.insert(pool.end(), part.begin(), part.end());
        });
    }

    // ===========================================================
    // Catalog build: size subtree_size < N (parallel within each size)
    // ===========================================================
    /**
     * @brief Build the catalog for a subtree size.
     * @param subtree_size The size of the subtree to build the catalog for. Always > 1.
     * @param pool The thread pool to use for parallelization.
     * @param catalog_threads The number of threads to use for parallelization.
     */
    void build_catalog_for_size_parallel(std::size_t subtree_size, ThreadPool& pool,
                                         std::size_t catalog_threads) {
        std::vector<PartitionView> partitions;
        std::vector<std::size_t> partition_pool;
        build_partitions_of_integer(subtree_size - 1U, partitions, partition_pool);

        // Per-thread local vectors to reduce contention.
        std::vector<std::vector<std::size_t>> local(catalog_threads);
        std::atomic<std::size_t> next{0U};

        for (std::size_t tid = 0U; tid < catalog_threads; ++tid) {
            pool.enqueue([&, tid] {
                auto& out = local[tid];

                for (;;) {
                    const std::size_t idx = next.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= partitions.size()) {
                        break;
                    }

                    const PartitionView& part_view = partitions[idx];
                    const std::size_t* parts = partition_pool.data() + part_view.offset;
                    const std::size_t len = part_view.length;

                    // Root has len children => at least len leaves.
                    if (len > M_) {
                        continue;
                    }

                    std::vector<std::size_t> chosen(len);

                    auto collect = [&](std::size_t root_id) -> bool {
                        out.push_back(root_id);
                        return true;
                    };

                    dfs_intern_canonical_by_construction(parts, len, chosen, collect);
                }
            });
        }

        pool.wait_for_idle();

        // Merge, sort, unique for determinism and canonical candidate ordering.
        std::vector<std::size_t> merged;
        for (auto& parts : local) {
            merged.insert(merged.end(), parts.begin(), parts.end());
        }
        std::sort(merged.begin(), merged.end());
        merged.erase(std::unique(merged.begin(), merged.end()), merged.end());

        interned_ids_by_size_[subtree_size] = std::move(merged);

        // Compute minimal leaf count for prune.
        std::size_t best = std::numeric_limits<std::size_t>::max();
        for (std::size_t node_id : interned_ids_by_size_[subtree_size]) {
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
    bool dfs_intern_canonical_by_construction(const std::size_t* parts, std::size_t len,
                                              std::vector<std::size_t>& chosen,
                                              Callback&& callback) {
        if (len == 0U) {
            return true;
        }

        std::vector<TreeFrame> frame_stack;
        frame_stack.reserve(len);

        // pos 0: no ID ordering constraint.
        {
            const auto& child0 = interned_ids_by_size_[parts[0]];
            frame_stack.push_back({0U, &child0, 0U, 0U});
        }

        while (!frame_stack.empty()) {
            auto& frame = frame_stack.back();

            if (frame.idx >= frame.cand->size()) {
                frame_stack.pop_back();
                continue;
            }

            const std::size_t cand_id = (*frame.cand)[frame.idx++];

            const std::size_t new_leaf_sum = frame.leaf_sum_before + leaf_count_by_id_[cand_id];
            if (new_leaf_sum > M_) {
                continue;
            }

            chosen[frame.pos] = cand_id;

            if (frame.pos == len - 1U) {
                // Intern node. intern_node_threadsafe will sort chosen internally for key.
                const std::size_t root_id = intern_node_threadsafe(chosen);
                if (leaf_count_by_id_[root_id] <= M_) {
                    if (!callback(root_id)) {
                        return false;
                    }
                }
                continue;
            }

            const std::size_t next_pos = frame.pos + 1U;
            const auto& next_cand = interned_ids_by_size_[parts[next_pos]];

            // Canonical constraint for equal-size run:
            std::size_t start = 0U;
            if (parts[next_pos] == parts[next_pos - 1U]) {
                const std::size_t next_min_id = chosen[next_pos - 1U];
                auto lower = std::lower_bound(next_cand.begin(), next_cand.end(), next_min_id);
                start = static_cast<std::size_t>(lower - next_cand.begin());
            }

            frame_stack.push_back({next_pos, &next_cand, start, new_leaf_sum});
        }

        return true;
    }
};

} // namespace treegen
