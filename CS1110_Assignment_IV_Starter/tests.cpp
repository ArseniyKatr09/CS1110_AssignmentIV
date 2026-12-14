#include "inventory.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Function>
void require_throws(Function function, const std::string& expected_message) {
    try {
        function();
    } catch (const std::exception& error) {
        require(std::string(error.what()).find(expected_message) !=
                    std::string::npos,
                "exception did not contain expected diagnostic");
        return;
    }
    throw std::runtime_error("expected an exception");
}

const std::string header = "event_id,op,sku,from,to,qty\n";

inventory::Report replay_text(const std::string& text,
                              std::int64_t max_stock = 1000000000LL) {
    std::istringstream input(text);
    return inventory::replay(input, {max_stock});
}

std::filesystem::path make_temp_directory() {
    const auto directory =
        std::filesystem::temp_directory_path() / "inventory_assignment_tests";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    return directory;
}

void write_file(const std::filesystem::path& path, const std::string& text) {
    std::ofstream output(path, std::ios::binary);
    output << text;
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input),
            std::istreambuf_iterator<char>()};
}

struct SpyPublisher final : inventory::ReportPublisher {
    int calls = 0;
    bool fail = false;
    std::string json;

    void publish(const std::filesystem::path&, std::string_view content) override {
        ++calls;
        json = content;
        if (fail) {
            throw std::runtime_error("forced write failure");
        }
    }
};

void configuration_validation() {
    std::istringstream valid(" \r\n{\"max_stock\" : 5}\t");
    require(inventory::read_config(valid).max_stock == 5,
            "whitespace around JSON tokens should be accepted");

    const char* invalid_configs[] = {
        "{}",
        "{\"max_stock\":0}",
        "{\"max_stock\":01}",
        "{\"max_stock\":2,}",
        "{\"max_stock\":2,\"extra\":3}",
        "{\"max_stock\":2.0}",
        "{\"max_stock\":2,\"max_stock\":3}",
    };
    for (const auto* text : invalid_configs) {
        std::istringstream invalid(text);
        bool rejected = false;
        try {
            (void)inventory::read_config(invalid);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        require(rejected, "invalid configuration should be rejected");
    }
}

void stock_limit() {
    const auto accepted = replay_text(header + "A,RECEIVE,X,,W,5\n", 5);
    require(accepted.stock.size() == 1 && accepted.stock[0].qty == 5,
            "exact stock limit should be accepted");

    std::istringstream too_many(header + "A,RECEIVE,X,,W,6");
    require_throws([&] { (void)inventory::replay(too_many, {5}); }, "A");
}

void issue_cannot_exceed_stock() {
    std::istringstream input(header + "I,ISSUE,X,W,,1");
    require_throws([&] { (void)inventory::replay(input, {9}); }, "I");
}

void duplicate_after_balance_changes() {
    const auto report = replay_text(
        header + "A,RECEIVE,X,,W,5\n"
                "B,ISSUE,X,W,,5\n"
                "A,RECEIVE,X,,W,5");
    require(report.applied == 2 && report.duplicates == 1,
            "repeat should not be reapplied after balance changes");
    require(report.stock.empty(), "final balance should remain zero");
}

void conflicting_id() {
    std::istringstream input(header + "A,RECEIVE,X,,W,1\n"
                                      "A,RECEIVE,X,,W,2");
    require_throws([&] { (void)inventory::replay(input, {5}); },
                   "conflicting event_id A");
}

void sorted_stock_and_wide_total() {
    std::istringstream input(
        header + "A,RECEIVE,Z,,W,1000000000\n"
                 "B,RECEIVE,A,,W,1000000000\n"
                 "C,RECEIVE,M,,X,1000000000");
    const auto report = inventory::replay(input, {1000000000});
    require(report.total_units == 3000000000LL,
            "total should use a 64-bit integer");
    require(report.stock.size() == 3, "expected three stock entries");
    require(report.stock[0].warehouse == "W" &&
                report.stock[0].sku == "A" && report.stock[1].sku == "Z" &&
                report.stock[2].warehouse == "X",
            "stock entries should be sorted by warehouse and SKU");
}

void move_checks_both_balances_first() {
    std::istringstream input(header + "A,RECEIVE,X,,D,5\n"
                                      "B,RECEIVE,X,,S,2\n"
                                      "C,MOVE,X,S,D,1");
    require_throws([&] { (void)inventory::replay(input, {5}); }, "C");
}

void invalid_row_reports_physical_line() {
    std::istringstream input(header + "A,RECEIVE,X,,W,1\n\n");
    require_throws([&] { (void)inventory::replay(input, {5}); }, "line 3");
}

void publisher_contract() {
    const auto directory = make_temp_directory();
    const auto config = directory / "config.json";
    const auto events = directory / "events.csv";
    const auto report = directory / "report.json";
    write_file(config, "{\"max_stock\":5}");
    write_file(events, header + "A,RECEIVE,X,,W,1\n");

    SpyPublisher publisher;
    std::ostringstream errors;
    require(inventory::run_with_publisher(config, events, report, publisher,
                                          errors) == 0 &&
                publisher.calls == 1,
            "publisher should be called once for a valid journal");

    write_file(events, header + "A,ISSUE,X,W,,1\n");
    publisher.calls = 0;
    require(inventory::run_with_publisher(config, events, report, publisher,
                                          errors) == 1 &&
                publisher.calls == 0,
            "publisher should not be called for an invalid journal");

    write_file(events, header + "A,RECEIVE,X,,W,1\n");
    publisher.calls = 0;
    publisher.fail = true;
    require(inventory::run_with_publisher(config, events, report, publisher,
                                          errors) == 1 &&
                publisher.calls == 1 &&
                errors.str().find("report.json") != std::string::npos,
            "publisher failure should return 1 and name report path");
}

void file_integration() {
    const auto directory = make_temp_directory();
    const auto config = directory / "config.json";
    const auto events = directory / "events.csv";
    const auto report = directory / "report.json";
    write_file(config, "{\"max_stock\":5}");
    write_file(events, header + "A,RECEIVE,X,,W,2\n");
    write_file(report, "OLD BYTES\n");

    std::ostringstream errors;
    require(inventory::run(config, events, report, errors) == 0,"valid run should succeed");
    require(read_file(report).find("\"qty\": 2") != std::string::npos,"successful run should replace old report");
    const auto successful_report = read_file(report);

    write_file(events, header + "A,RECEIVE,X,,W,2\nZ,ISSUE,X,W,,9");

    require(inventory::run(config, events, report, errors) == 1 && read_file(report) == successful_report,"late journal error should preserve old report bytes");

    require(inventory::run(config, directory / "missing.csv", report, errors) == 1 && read_file(report) == successful_report, "missing input should preserve old report bytes");
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        void (*run)();
    };
    const TestCase tests[] = {
        {"configuration validation", configuration_validation},
        {"stock limit", stock_limit},
        {"issue validation", issue_cannot_exceed_stock},
        {"duplicate after balance changes", duplicate_after_balance_changes},
        {"conflicting event ID", conflicting_id},
        {"sorted stock and 64-bit total", sorted_stock_and_wide_total},
        {"MOVE preconditions", move_checks_both_balances_first},
        {"line diagnostics", invalid_row_reports_physical_line},
        {"publisher contract", publisher_contract},
        {"file integration", file_integration},
    };

    int failures = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            std::cout << "PASS " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "FAIL " << test.name << ": " << error.what() << '\n';
        }
    }
    return failures == 0 ? 0 : 1;
}
