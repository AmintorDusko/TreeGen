
#pragma once
/** @file tests.hpp
 *  @brief Unit tests for the treegen library.
 */

#include <atomic>
#include <cstddef>
#include <exception>
#include <iostream>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "treegen.hpp"
#include "writer.hpp"

namespace treegen_tests {
using treegen::CallbackPolicy;
using treegen::render_subtree_parens;
using treegen::TreeGenerator;

// ---- Concept for tests
template <class TestType>
concept TestCase = requires(const TestType& test) {
    { TestType::name } -> std::convertible_to<std::string_view>;
    { test() } -> std::same_as<void>;
};

struct TestFailure final : std::runtime_error {
    using std::runtime_error::runtime_error;
};
/**
 * @brief Run a test case.
 * @param name Name of the test.
 * @param test_fn Function to run the test.
 */
inline auto run_test(std::string_view name, const std::function<void()>& test_fn) -> void {
    std::cout << "Running test: " << name << "...\n";
    test_fn();
    std::cout << "Test passed.\n";
}

/**
 * @brief Run a test case.
 * @param test Test case to run.
 */
template <TestCase TestType> inline auto run_test(const TestType& test) -> void {
    run_test(TestType::name, test);
}

struct TestConcepts {
    static constexpr std::string_view name = "test_concepts";

    auto operator()() const -> void {
        using treegen::CallbackConcept;

        using TestCallback = bool (*)(std::span<const std::size_t>);
        static_assert(CallbackConcept<TestCallback>);

        auto callback = [](std::span<const std::size_t>) -> bool { return true; };
        static_assert(CallbackConcept<decltype(callback)>);
        static_assert(CallbackConcept<decltype(callback)&>);
        static_assert(!CallbackConcept<std::size_t>);
    }
};

struct TestCountTrees {
    static constexpr std::string_view name = "test_count_trees";

    auto operator()() const -> void {
        auto count_trees = [](std::size_t total_nodes, std::size_t max_leaves,
                              std::size_t threads) -> std::size_t {
            TreeGenerator generator(total_nodes, max_leaves, threads);
            std::atomic<std::size_t> tree_count{0};

            generator.enumerate_parallel(
                threads,
                [&](std::span<const std::size_t>) -> bool {
                    tree_count.fetch_add(1, std::memory_order_relaxed);
                    return true;
                },
                CallbackPolicy::Concurrent);

            return tree_count.load(std::memory_order_relaxed);
        };

        const std::vector<std::tuple<std::size_t, std::size_t, std::size_t, std::size_t>>
            expected_counts = {
                {1, 1, 1, 1},  // N=1: single leaf (if M>=1) => 1
                {2, 1, 1, 1},  // N=2: root->leaf, leaves=1 => 1 tree if M>=1
                {3, 2, 2, 2},  // N=3, M=2: chain + 2-leaf tree => 2
                {3, 4, 2, 2},  // [M > N] N=3, M=4: chain + 2-leaf tree => 2
                {4, 3, 2, 4},  // provided example
                {7, 2, 2, 10}, // provided example
            };

        for (const auto& [node_count, max_leaf_count, thread_count, expected] : expected_counts) {
            const auto observed = count_trees(node_count, max_leaf_count, thread_count);
            if (observed != expected) {
                std::cerr << "Count test failed: N=" << node_count << " M=" << max_leaf_count
                          << " threads=" << thread_count << " expected=" << expected
                          << " got=" << observed << "\n";
                throw TestFailure("Count test failed.");
            }
        }
    }
};

struct TestPrintTrees {
    static constexpr std::string_view name = "test_print_trees";

    auto operator()() const -> void {
        struct UniqueStringCollector {
            std::unordered_set<std::string> unique_strings;
            std::mutex collector_mutex;

            auto insert(std::string&& value) -> void {
                std::lock_guard<std::mutex> lock_guard(collector_mutex);
                unique_strings.insert(std::move(value));
            }
        };

        // Callback to render each tree as a unique parentheses string.
        auto render_parens_set = [&](std::size_t total_nodes, std::size_t max_leaves,
                                     std::size_t threads) {
            TreeGenerator generator(total_nodes, max_leaves, threads);
            UniqueStringCollector collector;

            generator.enumerate_parallel(
                threads,
                [&](std::span<const std::size_t> root_identifiers) -> bool {
                    std::string parentheses_text;
                    parentheses_text.push_back('(');
                    for (std::size_t root_identifier : root_identifiers) {
                        render_subtree_parens(generator, root_identifier, parentheses_text);
                    }
                    parentheses_text.push_back(')');
                    collector.insert(std::move(parentheses_text));
                    return true;
                },
                CallbackPolicy::Concurrent);

            return collector.unique_strings;
        };

        const std::vector<
            std::tuple<std::size_t, std::size_t, std::size_t, std::unordered_set<std::string>>>
            expected_trees = {
                {4, 3, 2, {"(((())))", "((()()))", "((())())", "(()()())"}}, // provided example
                {7,
                 2,
                 2,
                 {"((((((()))))))", "(((((()())))))", "((((()(())))))", "(((())((()))))",
                  "((((())(()))))", "((()(((())))))", "((((())))(()))", "(((((()))))())",
                  "(((()((())))))", "(((()))((())))"}}, // provided example
                {3, 4, 2, {"((()))", "(()())"}},        // M > N
                {1, 1, 1, {"()"}},                      // N=1: one node, one leaf
                {2, 1, 1, {"(())"}},                    // N=2: two nodes, one leaf
                {10, 1, 2, {"(((((((((())))))))))"}},   // N=10, M=1
            };

        for (const auto& [node_count, max_leaf_count, thread_count, expected] : expected_trees) {
            const auto observed = render_parens_set(node_count, max_leaf_count, thread_count);
            if (observed != expected) {
                std::cerr << "Parens-set test failed: N=" << node_count << " M=" << max_leaf_count
                          << " threads=" << thread_count << "\n";
                std::cerr << "Expected:\n";
                for (const auto& str : expected) {
                    std::cerr << str << '\n';
                }
                std::cerr << "Got:\n";
                for (const auto& str : observed) {
                    std::cerr << str << '\n';
                }
                throw TestFailure("Parens-set test failed");
            }
        }
    }
};

/**
 * @brief Run a suite of unit tests.
 * @return true if all tests pass, false otherwise.
 */
inline auto run_unit_tests() -> bool {
    try {
        run_test(TestConcepts{});
        run_test(TestCountTrees{});
        run_test(TestPrintTrees{});

        std::cout << "All tests passed.\n";
        return true;
    } catch (const TestFailure& e) {
        std::cerr << e.what() << '\n';
        return false;
    } catch (const std::exception& e) {
        std::cerr << "[UNIT TEST ERROR] Unexpected exception: " << e.what() << '\n';
        return false;
    } catch (...) {
        std::cerr << "[UNIT TEST ERROR] Unknown non-std exception.\n";
        return false;
    }
}
} // namespace treegen_tests