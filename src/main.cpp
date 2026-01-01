// main.cpp
#include <atomic>
#include <chrono>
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
#include "tests.hpp" // unit tests
#include "treegen.hpp"
#include "treegen_callbacks.hpp"
#include "writer.hpp"

namespace {

using treegen::CallbackPolicy;
using treegen::TreeGenerator;

using treegen::PrinterMode;
using treegen::render_subtree_parens;

using SteadyClock = std::chrono::steady_clock;

using treegen_tests::run_unit_tests;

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
                           PrinterMode printer_mode, std::size_t thread_count) -> void {
    using namespace treegen::callbacks;
    std::atomic<std::size_t> emitted_trees{0};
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
inline auto run_example_suite(TreeGenerator& generator, std::size_t thread_count) -> void {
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

        args_data parsed_args = parse_arguments(argc, argv);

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

        std::size_t produced = 0U;
        auto user_defined_callback = [&](std::span<const std::size_t> root_identifiers) -> bool {
            std::string parentheses_text;

            parentheses_text.push_back('(');
            for (std::size_t root_identifier : root_identifiers) {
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
