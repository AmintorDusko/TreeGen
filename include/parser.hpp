#pragma once
/** @file parser.hpp
 *  @brief Command line argument parsing and usage.
 */

#include <array>
#include <exception>
#include <iostream>
#include <optional>
#include <ranges>
#include <string>

#include "treegen.hpp"

namespace treegen::parser {

/** @brief Command line arguments.
 *  @details Parsed command line arguments.
 */
struct args_data {
    std::size_t node_count;
    std::size_t max_leaf_count;
    std::size_t thread_count = 1;
    CallbackPolicy callback_policy = CallbackPolicy::Concurrent;
    PrinterMode printer_mode = PrinterMode::None;
};

/** @brief Check if flag is present in command line arguments.
 *  @param argc Number of command line arguments.
 *  @param argv Command line arguments.
 *  @param flag Name of flag to search for.
 *  @return true if flag is present, false otherwise.
 */
[[nodiscard]] inline auto has_flag(int argc, char** argv, std::string_view flag) -> bool {
    for (int argument_index = 1; argument_index < argc; ++argument_index) {
        if (std::string_view(argv[argument_index]).starts_with(flag)) {
            return true;
        }
    }
    return false;
}

/** @brief Find value for flag in command line arguments.
 *  @param argc Number of command line arguments.
 *  @param argv Command line arguments.
 *  @param flag Name of flag to search for.
 *  @return Value after delimiter, or std::nullopt if flag is not present.
 */
[[nodiscard]] inline auto
find_flag_value(int argc, char** argv, std::string_view flag) -> std::optional<std::string_view> {
    constexpr std::array<char, 2> sep = {' ', '='};
    using std::ranges::find;
    for (int arg_i = 1; arg_i < argc; ++arg_i) {
        std::string_view arg_view(argv[arg_i]);
        // If match "--flag", return value after delimiter.
        if (arg_view.starts_with(flag)) {
            // Check for delimiter and reject possible collisions.
            const std::size_t pos = flag.size();
            if (arg_view.size() > pos) {
                const char delimiter = arg_view[pos];
                if (find(sep, delimiter) != sep.end()) {
                    return arg_view.substr(pos + 1);
                }
            }
        }
    }
    return std::nullopt;
}

/** @brief Parse value from string.
 * @tparam dataT Type of value to parse.
 * @param flag_value String to parse.
 * @param flag_name Name of flag for error messages.
 */
template <typename dataT>
[[nodiscard]] dataT parse_value(std::string_view flag_value, std::string_view flag_name);

// Specialization for std::size_t
template <>
[[nodiscard]] inline auto parse_value<std::size_t>(std::string_view flag_value,
                                                   std::string_view flag_name) -> std::size_t {
    try {
        std::size_t parsed_length = 0U;
        const std::size_t value = std::stoull(std::string(flag_value), &parsed_length);
        if (parsed_length != flag_value.size()) {
            throw std::runtime_error("Trailing characters in " + std::string(flag_name));
        }
        return value;
    } catch (const std::exception& exception) {
        throw std::runtime_error(std::string("Invalid integer for ") + std::string(flag_name) +
                                 ": '" + std::string(flag_value) + "' (" + exception.what() + ")");
    }
}

// Specialization for CallbackPolicy
template <>
[[nodiscard]] inline auto
parse_value<CallbackPolicy>(std::string_view flag_value,
                            std::string_view flag_name) -> CallbackPolicy {
    if (flag_value == "concurrent") {
        return CallbackPolicy::Concurrent;
    }
    if (flag_value == "serialized") {
        return CallbackPolicy::Serialized;
    }
    throw std::runtime_error("Invalid value for flag: " + std::string(flag_name) + ": " +
                             std::string(flag_value));
}

// Specialization for PrinterMode
template <>
[[nodiscard]] inline auto parse_value<PrinterMode>(std::string_view flag_value,
                                                   std::string_view flag_name) -> PrinterMode {
    if (flag_value == "rootids") {
        return PrinterMode::RootIds;
    }
    if (flag_value == "parens") {
        return PrinterMode::Parens;
    }
    if (flag_value == "ascii") {
        return PrinterMode::Ascii;
    }
    if (flag_value == "none") {
        return PrinterMode::None;
    }
    throw std::runtime_error("Invalid value for flag: " + std::string(flag_name) + ": " +
                             std::string(flag_value));
}

inline auto print_usage(std::string_view executable_name) -> void {
    std::cerr << "Usage:\n";
    std::cerr << "  " << executable_name
              << " --NodeCount=<std::size_t> --MaxLeaves=<std::size_t> [--threads=<std::size_t>]"
              << " [--bench=print|format|compute]" << " [--policy=concurrent|serialized]"
              << " [--printer=rootids|parens|ascii|none]" << " [--tests]" << " [--examples]\n";
}

/** @brief Get optional argument from command line arguments.
 *  @tparam DataT Type of value to parse.
 *  @param argc Number of command line arguments.
 *  @param argv Command line arguments.
 *  @param flag Name of flag to search for.
 *  @param flag_name Name of flag for error messages.
 *  @return Parsed value, or std::nullopt if flag is not present.
 */
template <typename DataT>
[[nodiscard]] auto get_argument_optional(int argc, char** argv, std::string_view flag,
                                         std::string_view flag_name) -> std::optional<DataT> {
    auto flag_value = find_flag_value(argc, argv, flag);
    if (flag_value) {
        return parse_value<DataT>(flag_value.value(), flag_name);
    }
    return std::nullopt;
}

/** @brief Get required argument from command line arguments.
 *  @tparam DataT Type of value to parse.
 *  @param argc Number of command line arguments.
 *  @param argv Command line arguments.
 *  @param flag Name of flag to search for.
 *  @param flag_name Name of flag for error messages.
 *  @return Parsed value.
 */
template <typename DataT>
[[nodiscard]] auto get_argument_required(int argc, char** argv, std::string_view flag,
                                         std::string_view flag_name) -> DataT {
    auto flag_value = find_flag_value(argc, argv, flag);
    if (flag_value) {
        return parse_value<DataT>(flag_value.value(), flag_name);
    }
    throw std::runtime_error("Missing required argument: " + std::string(flag_name));
}

/** @brief Parse command line arguments.
 *  @param argc Number of command line arguments.
 *  @param argv Command line arguments.
 *  @return Parsed command line arguments.
 */
[[nodiscard]] inline auto parse_arguments(int argc, char** argv) -> args_data {
    // Parse command line arguments.

    if (argc < 3) {
        print_usage(argv[0]);
        throw std::runtime_error("Invalid command line arguments");
    }

    if (has_flag(argc, argv, "--help") || has_flag(argc, argv, "-h")) {
        print_usage(argv[0]);
        std::exit(0);
    }

    // Check for required arguments.
    if (!has_flag(argc, argv, "--NodeCount")) {
        std::cerr << "Missing required arguments\n";
        std::cerr << "----------------------------------------\n";
        print_usage(argv[0]);
        throw std::runtime_error("Missing --NodeCount=<std::size_t> argument");
    }
    if (!has_flag(argc, argv, "--MaxLeaves")) {
        std::cerr << "Missing required arguments\n";
        std::cerr << "----------------------------------------\n";
        print_usage(argv[0]);
        throw std::runtime_error("Missing --MaxLeaves=<std::size_t> argument");
    }
    args_data parsed_args;
    parsed_args.node_count =
        get_argument_required<std::size_t>(argc, argv, "--NodeCount", "Node Count");
    parsed_args.max_leaf_count =
        get_argument_required<std::size_t>(argc, argv, "--MaxLeaves", "Max Leaves");

    // Check for optional arguments.
    parsed_args.thread_count =
        get_argument_optional<std::size_t>(argc, argv, "--threads", "threads").value_or(1U);
    parsed_args.callback_policy =
        get_argument_optional<CallbackPolicy>(argc, argv, "--policy", "policy")
            .value_or(CallbackPolicy::Concurrent);
    parsed_args.printer_mode =
        get_argument_optional<PrinterMode>(argc, argv, "--printer", "printer")
            .value_or(PrinterMode::None);
    return parsed_args;
}
} // namespace treegen::parser