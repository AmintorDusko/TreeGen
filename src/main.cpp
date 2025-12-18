// main.cpp
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "parser.hpp"
#include "treegen.hpp"
#include "treegen_callbacks.hpp"
#include "writer.hpp"

namespace {

using treegen::CallbackPolicy;
using treegen::TreeGenerator;

using treegen::PrinterMode;
using treegen::render_subtree_parens;

using SteadyClock = std::chrono::steady_clock;

/**
 * @brief Run a suite of unit tests.
 * @return true if all tests pass, false otherwise.
 */
inline auto run_unit_tests() -> bool {
    std::cout << "Checking against CallbackConcept...\n";
    using treegen::CallbackConcept;
    using TestCallback = bool (*)(std::span<const int>);
    static_assert(CallbackConcept<TestCallback>);
    auto callback = [](std::span<const int>) -> bool { return true; };
    static_assert(CallbackConcept<decltype(callback)>);

    static_assert(!CallbackConcept<int>);

    {
        auto count_trees = [](int total_nodes, int max_leaves, int threads) -> std::uint64_t {
            TreeGenerator generator(total_nodes, max_leaves, threads);
            std::atomic<std::uint64_t> tree_count{0};

            generator.enumerate_parallel(
                threads,
                [&](std::span<const int>) -> bool {
                    tree_count.fetch_add(1, std::memory_order_relaxed);
                    return true;
                },
                CallbackPolicy::Concurrent);

            return tree_count.load(std::memory_order_relaxed);
        };

        const std::vector<std::tuple<int, int, int, std::uint64_t>> expected_counts = {
            {1, 1, 1, 1},  // N=1: single leaf (if M>=1) => 1
            {2, 1, 1, 1},  // N=2: root->leaf, leaves=1 => 1 tree if M>=1
            {3, 2, 2, 2},  // N=3, M=2: chain + 2-leaf tree => 2
            {3, 4, 2, 2},  // [M > N] N=3, M=4: chain + 2-leaf tree => 2
            {4, 3, 2, 4},  // provided example
            {7, 2, 2, 10}, // provided example
        };

        std::cout << "Running tests (count)...\n";
        for (const auto& [node_count, max_leaf_count, thread_count, expected] : expected_counts) {
            const auto observed = count_trees(node_count, max_leaf_count, thread_count);
            if (observed != expected) {
                std::cerr << "Count test failed: N=" << node_count << " M=" << max_leaf_count
                          << " threads=" << thread_count << " expected=" << expected
                          << " got=" << observed << "\n";
                return false;
            }
        }
    }
    {
        struct UniqueStringCollector {
            std::unordered_set<std::string> unique_strings;
            std::mutex collector_mutex;

            auto insert(std::string&& value) -> void {
                std::lock_guard<std::mutex> lock_guard(collector_mutex);
                unique_strings.insert(std::move(value));
            }
        };

        // Callback to render each tree as a unique parentheses string.
        auto render_parens_set = [&](int total_nodes, int max_leaves, int threads) {
            TreeGenerator generator(total_nodes, max_leaves, threads);
            UniqueStringCollector collector;

            generator.enumerate_parallel(
                threads,
                [&](std::span<const int> root_identifiers) -> bool {
                    std::string parentheses_text;
                    parentheses_text.push_back('(');
                    for (int root_identifier : root_identifiers) {
                        render_subtree_parens(generator, root_identifier, parentheses_text);
                    }
                    parentheses_text.push_back(')');
                    collector.insert(std::move(parentheses_text));
                    return true;
                },
                CallbackPolicy::Concurrent);

            return collector.unique_strings;
        };

        std::cout << "Running tests with provided examples (parens-set)...\n";
        const std::vector<std::tuple<int, int, int, std::unordered_set<std::string>>>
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
                return false;
            }
        }
    }
    std::cout << "All tests passed.\n";
    return true;
}

/**
 * @brief Run a suite of benchmarks with different configurations.
 *
 * @param generator TreeGenerator instance (catalog already built).
 * @param policy CallbackPolicy to use.
 * @param printer_mode PrinterMode to use.
 * @param thread_count Number of threads to use for enumeration.
 *
 */
inline auto run_benchmarks(TreeGenerator& generator, CallbackPolicy policy,
                           PrinterMode printer_mode, int thread_count) -> void {
    using namespace treegen::callbacks;
    std::atomic<std::uint64_t> emitted_trees{0};
    ComputeCallback compute_callback{emitted_trees};
    PrintCallback print_callback{generator, printer_mode};
    FormatCallback format_callback{generator, printer_mode};

    const auto print_start = SteadyClock::now();
    generator.enumerate_parallel(thread_count, print_callback, policy);
    const auto print_end = SteadyClock::now();

    const auto print_elapsed_milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(print_end - print_start).count();

    const auto format_start = SteadyClock::now();
    generator.enumerate_parallel(thread_count, format_callback, policy);
    const auto format_end = SteadyClock::now();

    const auto format_elapsed_milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(format_end - format_start).count();

    std::string_view policy_text =
        (policy == CallbackPolicy::Concurrent) ? "concurrent" : "serialized";

    const auto compute_start = SteadyClock::now();
    generator.enumerate_parallel(thread_count, compute_callback, policy);
    const auto compute_end = SteadyClock::now();

    const auto compute_elapsed_milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(compute_end - compute_start).count();

    std::cout << "  printer=" << treegen::to_string(printer_mode) << " policy=" << policy_text
              << " emitted trees=" << emitted_trees << " print_ms=" << print_elapsed_milliseconds
              << " ms" << " format_ms=" << format_elapsed_milliseconds << " ms"
              << " compute_ms=" << compute_elapsed_milliseconds << " ms" << "\n";
}
/**
 * @brief Run a suite of examples with different configurations.
 *
 * @param generator TreeGenerator instance (catalog already built).
 * @param thread_count Number of threads to use for enumeration.
 *
 */
inline auto run_example_suite(TreeGenerator& generator, int thread_count) -> void {
    std::cout << "\nExamples formed by varying printer and policy:\n";

    const std::vector<CallbackPolicy> policies = {CallbackPolicy::Serialized,
                                                  CallbackPolicy::Concurrent};
    // const std::vector<BenchmarkMode> benchmark_modes = {
    //     BenchmarkMode::Compute, BenchmarkMode::Format, BenchmarkMode::Print};
    const std::vector<PrinterMode> printer_modes = {PrinterMode::None, PrinterMode::RootIds,
                                                    PrinterMode::Parens, PrinterMode::Ascii};

    using namespace treegen::callbacks;

    for (CallbackPolicy policy : policies) {
        for (PrinterMode printer_mode : printer_modes) {
            run_benchmarks(generator, policy, printer_mode, thread_count);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        using namespace treegen::parser;

        // Run unit tests and exit.
        if (has_flag(argc, argv, "--tests")) {
            std::cout << "Running unit tests...\n";
            std::cout << "----------------------------------------\n";
            if (!run_unit_tests()) {
                throw std::runtime_error("Tests failed.");
            }
            std::cout << "----------------------------------------\n";
            return 0;
        }

        args parsed_args = parse_arguments(argc, argv);

        // Build generator (catalog build happens in constructor).
        const auto build_start_time = SteadyClock::now();
        TreeGenerator generator(parsed_args.node_count, parsed_args.max_leaf_count,
                                parsed_args.thread_count);
        const auto build_end_time = SteadyClock::now();

        // Run examples and exit.
        if (has_flag(argc, argv, "--examples")) {
            run_example_suite(generator, parsed_args.thread_count);
            return 0;
        }

        // Print configuration.
        std::cout << "Config:\n";
        std::cout << "  N=" << parsed_args.node_count << " M=" << parsed_args.max_leaf_count
                  << " threads=" << parsed_args.thread_count << "\n";
        std::cout << "  policy="
                  << ((parsed_args.callback_policy == CallbackPolicy::Concurrent) ? "concurrent"
                                                                                  : "serialized")
                  << "\n";
        std::cout << "  printer=" << treegen::to_string(parsed_args.printer_mode) << "\n";
        std::cout << "  catalog_interned_nodes=" << generator.interned_node_count() << "\n";
        std::cout << "  build_time_ms="
                  << std::chrono::duration_cast<std::chrono::milliseconds>(build_end_time -
                                                                           build_start_time)
                         .count()
                  << "\n";

        // Run benchmarks and a user-defined callback with the user-specified configuration.
        const auto enumeration_start_time = SteadyClock::now();
        run_benchmarks(generator, parsed_args.callback_policy, parsed_args.printer_mode,
                       parsed_args.thread_count);
        const auto enumeration_end_time = SteadyClock::now();

        const auto enumeration_milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  enumeration_end_time - enumeration_start_time)
                                                  .count();

        std::cout << "Enumeration done.\n";
        std::cout << "  enum_time_ms=" << enumeration_milliseconds << " ms" << "\n";

        // User-defined callback example: collect unique parentheses encodings and stop early.
        constexpr std::size_t max_produced = 5;
        std::cout << "\nUser-defined callback example (collect parens encodings, stop after "
                  << max_produced << " results):\n";
        std::mutex set_mutex;
        std::unordered_set<std::string> encodings;

        std::uint64_t produced = 0;
        auto user_defined_callback = [&](std::span<const int> root_identifiers) -> bool {
            std::string parentheses_text;

            parentheses_text.push_back('(');
            for (int root_identifier : root_identifiers) {
                render_subtree_parens(generator, root_identifier, parentheses_text);
            }
            parentheses_text.push_back(')');

            {
                std::lock_guard<std::mutex> lock_guard(set_mutex);
                encodings.insert(std::move(parentheses_text));
                if (encodings.size() >= max_produced) {
                    return false;
                }
            }

            ++produced;
            return true;
        };

        generator.enumerate_parallel(parsed_args.thread_count, user_defined_callback,
                                     CallbackPolicy::Serialized);
        std::cout << "  collected=" << encodings.size() << " unique encodings:\n";
        for (const std::string& encoding : encodings) {
            std::cout << "  " << encoding << "\n";
        }

        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "Error: " << exception.what() << "\n";
        return 1;
    }
}
