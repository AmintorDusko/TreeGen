#pragma once
/**
 * @file treegen_callbacks.hpp
 * @brief Reusable callbacks for TreeGenerator enumeration.
 *
 * Callback contract:
 *   bool callback(std::span<const std::size_t> root_child_ids);
 *   Return false to stop enumeration early.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <span>
#include <string>
#include <string_view>

#include "hash_utils.hpp"
#include "treegen.hpp"
#include "writer.hpp"

namespace treegen::callbacks {

/** @brief Minimal callback.
 * While only computing the number of trees, this callback measures the generator compute cost.
 */
class ComputeCallback {
  public:
    explicit ComputeCallback(std::atomic<std::size_t>& emitted) : emitted_(emitted){};

    /** @brief Callback body: return true.
     *
     * @param root_child_ids Identifiers of the root's children.
     * @return Always true (never early exit).
     */
    [[nodiscard]] auto
    operator()([[maybe_unused]] std::span<const std::size_t> root_child_ids) -> bool {
        emitted_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

  private:
    std::atomic<std::size_t>& emitted_;
};

/**
 * @brief Formatting callback: renders to a string (but does not print).
 *
 * This measures formatting cost without I/O.
 *
 * - generator: TreeGenerator instance (catalog already built).
 * - printer_mode: RootIds, Parens, Ascii, or None (default)
 */
class FormatCallback {
  public:
    FormatCallback(const TreeGenerator& generator, PrinterMode printer_mode)
        : generator_(generator), printer_mode_(printer_mode){};

    /** @brief Callback body: return true.
     *
     * @param root_child_ids Identifiers of the root's children.
     * @return Always true (never early exit).
     */
    [[nodiscard]] auto operator()(std::span<const std::size_t> root_child_ids) -> bool {

        std::string rendered_text;
        constexpr std::size_t reserved_size_ = 256;
        rendered_text.reserve(reserved_size_);

        switch (printer_mode_) {
        case PrinterMode::RootIds:
            for (std::size_t root_identifier : root_child_ids) {
                rendered_text.append(std::to_string(root_identifier));
                rendered_text.push_back(' ');
            }
            break;

        case PrinterMode::Parens:
            rendered_text.push_back('(');
            for (std::size_t root_identifier : root_child_ids) {
                render_subtree_parens(generator_, root_identifier, rendered_text);
            }
            rendered_text.push_back(')');
            break;

        case PrinterMode::Ascii: {
            rendered_text.append("o\n");
            const std::string prefix;
            for (std::size_t root_index = 0U; root_index < root_child_ids.size(); ++root_index) {
                const bool last_child = (root_index + 1 == root_child_ids.size());
                render_node_ascii(generator_, root_child_ids[root_index], rendered_text, prefix,
                                  last_child);
            }
        } break;

        case PrinterMode::None:
        default:
            break;
        }

        return true;
    }

  private:
    const TreeGenerator& generator_;
    PrinterMode printer_mode_;
};

/**
 * @brief Printing callback: renders and pushes lines to an asynchronous WriterThread.
 *
 * This measures the I/O bound case.
 *
 * - generator: TreeGenerator instance (catalog already built).
 * - printer_mode: RootIds, Parens, Ascii, or None (default)
 */
class PrintCallback {
  public:
    PrintCallback(const TreeGenerator& generator, PrinterMode printer_mode)
        : generator_(generator), printer_mode_(printer_mode), writer_thread_(std::cout) {}

    /** @brief Callback body: return true.
     *
     * @param root_child_ids Identifiers of the root's children.
     * @return Always true (never early exit).
     */
    [[nodiscard]] auto operator()(std::span<const std::size_t> root_child_ids) -> bool {
        constexpr std::size_t reserved_size_ = 256;

        switch (printer_mode_) {
        case PrinterMode::RootIds: {
            std::string line;
            line.reserve(reserved_size_ / 2);
            for (std::size_t root_identifier : root_child_ids) {
                line.append(std::to_string(root_identifier));
                line.push_back(' ');
            }
            line.push_back('\n');
            writer_thread_.push(std::move(line));
        } break;

        case PrinterMode::Parens: {
            std::string line;
            line.reserve(reserved_size_);
            line.push_back('(');
            for (std::size_t root_identifier : root_child_ids) {
                render_subtree_parens(generator_, root_identifier, line);
            }
            line.push_back(')');
            line.push_back('\n');
            writer_thread_.push(std::move(line));
        } break;

        case PrinterMode::Ascii: {
            std::string tree_text;
            tree_text.reserve(reserved_size_);
            tree_text.append("o\n");
            const std::string prefix;
            for (std::size_t root_index = 0U; root_index < root_child_ids.size(); ++root_index) {
                const bool last_child = (root_index + 1 == root_child_ids.size());
                render_node_ascii(generator_, root_child_ids[root_index], tree_text, prefix,
                                  last_child);
            }
            tree_text.push_back('\n');
            writer_thread_.push(std::move(tree_text));
        } break;

        case PrinterMode::None:
        default:
            break;
        }
        return true;
    }

  private:
    const TreeGenerator& generator_;
    PrinterMode printer_mode_;
    WriterThread writer_thread_;
};

} // namespace treegen::callbacks
