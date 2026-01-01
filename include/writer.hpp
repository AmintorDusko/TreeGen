#pragma once
/** @file writer.hpp
 *  @brief Thread-safe printing and rendering helpers.
 */

#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include <iostream>

namespace treegen {
// ------------------------------------------------------------
// Rendering and Printing helpers
// ------------------------------------------------------------

/** @brief Modes for printing trees. */
enum class PrinterMode { None, RootIds, Parens, Ascii };

/** @brief Convert PrinterMode to string. */
inline auto to_string(PrinterMode printer_mode) -> std::string_view {
    switch (printer_mode) {
    case PrinterMode::RootIds:
        return "rootids";
    case PrinterMode::Parens:
        return "parens";
    case PrinterMode::Ascii:
        return "ascii";
    case PrinterMode::None:
    default:
        return "none";
    }
}

/** @brief Render an interned subtree in canonical parentheses form.
 * Modified Newick Format (Parenthesis Structure)
 * Leaf => "()"
 * Internal => "(" + children + ")"
 * @param gen The tree generator.
 * @param node_id The node id to render.
 * @param out The string to append the rendered tree to.
 */
template <class TreeGenerator>
static inline void render_subtree_parens(const TreeGenerator& gen, std::size_t node_id,
                                         std::string& out) {
    out.push_back('(');
    for (std::size_t child : gen.children_of(node_id)) {
        render_subtree_parens(gen, child, out);
    }
    out.push_back(')');
}

/** @brief Render an interned subtree as an ASCII/Unicode tree.
 *
 * @param gen The tree generator.
 * @param node_id The node id to render.
 * @param out The string to append the rendered tree to.
 * @param prefix The prefix to add before each line.
 * @param last Whether this is the last child of the parent.
 */
template <class TreeGenerator>
static inline void render_node_ascii(const TreeGenerator& gen, std::size_t node_id,
                                     std::string& out, const std::string& prefix, bool last) {
    out += prefix;
    out += (last ? "└─ " : "├─ ");
    out += "o\n";

    const auto children = gen.children_of(node_id);
    if (children.empty()) {
        return;
    }

    const std::string next_prefix = prefix + (last ? "   " : "│  ");
    for (std::size_t i = 0U; i < children.size(); ++i) {
        render_node_ascii(gen, children[i], out, next_prefix, i + 1 == children.size());
    }
}

// ============================================================
// WriterThread
// ============================================================

/**
 * @brief A single dedicated writer thread owns an ostream.
 *
 * @details A single dedicated writer thread owns an ostream.
 * Producers (worker threads) push strings to a bounded queue.
 * This avoids interleaving on std::cout and reduces lock contention.
 *
 * @param ostream The ostream to write to.
 * @param max_queue_items The maximum number of items in the queue.
 */
class WriterThread {
  public:
    explicit WriterThread(std::ostream& ostream, const std::size_t max_queue_items = (1U << 18))
        : ostream(ostream), max_queue_items_(max_queue_items),
          writer_thread_(&WriterThread::writer_loop, this) {}

    ~WriterThread() {
        close();
    }

    // Thread-safe: multiple producers may call push().
    // Blocks if queue is full (backpressure).
    void push(std::string text) {
        std::unique_lock<std::mutex> lock(queue_mutex_);

        cv_queue_not_full_.wait(lock,
                                [&] { return is_closed_ || queue_.size() < max_queue_items_; });

        if (is_closed_) {
            return;
        }

        queue_.push_back(std::move(text));
        cv_queue_not_empty_.notify_one();
    }

    // Close queue and join writer thread.
    void close() {
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (is_closed_) {
                return;
            }
            is_closed_ = true;
        }
        cv_queue_not_empty_.notify_all();
        cv_queue_not_full_.notify_all();

        if (writer_thread_.joinable()) {
            writer_thread_.join();
        }
    }

  private:
    void writer_loop() {
        std::deque<std::string> local_batch;

        for (;;) {
            {
                std::unique_lock<std::mutex> lock(queue_mutex_);
                cv_queue_not_empty_.wait(lock, [&] { return is_closed_ || !queue_.empty(); });

                if (is_closed_ && queue_.empty()) {
                    break;
                }

                // Drain queue quickly under lock, then write without lock.
                local_batch.swap(queue_);
                cv_queue_not_full_.notify_all();
            }

            for (auto& str : local_batch) {
                ostream << str;
            }
            local_batch.clear();
        }

        ostream.flush();
    }

    std::ostream& ostream;
    const std::size_t max_queue_items_;
    std::mutex queue_mutex_;
    std::condition_variable cv_queue_not_empty_;
    std::condition_variable cv_queue_not_full_;
    std::deque<std::string> queue_;
    bool is_closed_ = false;
    std::thread writer_thread_;
};

} // namespace treegen