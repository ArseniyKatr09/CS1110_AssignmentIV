#include "inventory.hpp"

#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace inventory {
    namespace {
        std::string trim_whitespace(const std::string& text) {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) {
                return {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        }

        std::int64_t parse_positive_integer(const std::string& text,
                                    std::int64_t maximum,
                                    const std::string& field_name) {
            if (text.empty() || (text.size() > 1 && text.front() == '0')) {
                throw std::runtime_error("invalid " + field_name);
            }

            std::int64_t value = 0;
            for (const char character : text) {
                if (character < '0' || character > '9') {
                    throw std::runtime_error("invalid " + field_name);
                }
                const auto digit = static_cast<std::int64_t>(character - '0');
                if (value > (maximum - digit) / 10) {
                    throw std::runtime_error("invalid " + field_name);
                }
                value = value * 10 + digit;
            }

            if (value < 1) {
                throw std::runtime_error("invalid " + field_name);
            }
            return value;
        }

        bool is_identifier(std::string& text) {
            if (text.empty() || text.size() > 32) {
                return false;
            }
            for (const char character : text) {
                if (!(character >= 'A' && character <= 'Z') && !(character >= '0' && character <= '9') && character != '_') {
                    return false;
                }
            }
            return true;
        }

        std::string path_string(const std::filesystem::path& path) {
            return path.string();
        }

        class FilePublisher final : public ReportPublisher {
        public:
            void publish(const std::filesystem::path& destination,
                         std::string_view json) override {
                static unsigned long sequence = 0;
                auto temporary = destination;
                temporary += ".tmp." + std::to_string(++sequence);

                try {
                    {
                        std::ofstream output(temporary,
                                             std::ios::binary | std::ios::trunc);
                        if (!output) {
                            throw std::runtime_error("cannot open temporary report");
                        }
                        output.write(json.data(),
                                     static_cast<std::streamsize>(json.size()));
                        output.close();
                        if (!output) {
                            throw std::runtime_error("cannot write temporary report");
                        }
                    }

                    std::error_code error;
                    std::filesystem::rename(temporary, destination, error);
                    if (error) {
                        throw std::runtime_error("cannot replace report: " +
                                                 error.message());
                    }
                } catch (...) {
                    std::error_code ignored;
                    std::filesystem::remove(temporary, ignored);
                    throw;
                }
            }
        };

    }

Config read_config(std::istream& input) {

        std::ostringstream buffer;
        buffer << input.rdbuf();
        if (input.bad()) {
            throw std::runtime_error("cannot read configuration");
        }
        const std::string json = trim_whitespace(buffer.str());
        const std::string key = "\"max_stock\"";

        std::size_t position = 0;

        const auto skip_whitespace = [&]() {
            while (position < json.length() && (json[position] == ' ' || json[position] == '\t' ||
                  json[position] == '\r' || json[position] == '\n')) {
                ++position;
            }
        };
        skip_whitespace();
        if (position >= json.size() || json[position++] != '{') {
            throw std::runtime_error("invalid JSON object");
        }
        skip_whitespace();

        if (json.compare(position, key.size(), key) != 0) {
            throw std::runtime_error("expected max_stock field");
        }
        position += key.size();
        skip_whitespace();
        if (position >= json.size() || json[position++] != ':') {
            throw std::runtime_error("expected colon");
        }
        skip_whitespace();

        const auto number_start = position;
        while (position < json.size() && json[position] >= '0' &&
               json[position] <= '9') {
            ++position;
               }
        const auto max_stock = parse_positive_integer(
            json.substr(number_start, position - number_start), 1000000000LL,
            "max_stock");

        skip_whitespace();
        if (position >= json.size() || json[position++] != '}') {
            throw std::runtime_error("unexpected or missing JSON field");
        }
        skip_whitespace();
        if (position != json.size()) {
            throw std::runtime_error("trailing JSON characters");
        }
        return {max_stock};

}

Report replay(std::istream& csv, const Config& config) {
        if (config.max_stock < 1 || config.max_stock > 1000000000LL) {
            throw std::runtime_error("invalid max_stock configuration");
        }
        std::string line;
        std::size_t line_number = 0;
        if (!std::getline(csv, line)) {
            throw std::runtime_error("line 1: missing CSV header");
        }
        ++line_number;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line != "event_id,op,sku,from,to,qty") {
            throw std::runtime_error("line 1: invalid CSV header");
        }
        using StockKey = std::pair<std::string, std::string>;
        struct Event {
            std::string operation;
            std::string sku;
            std::string from;
            std::string to;
            std::string quantity;
        };

        std::map<StockKey, std::int64_t> balances;
        std::map<std::string, Event> seen_events;
        Report report;

        while (std::getline(csv, line)) {
            ++line_number;
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }

            try {
                if (line.empty()) {
                    throw std::runtime_error("empty row");
                }

                std::vector<std::string> fields;
                std::size_t start = 0;
                while (true) {
                    const auto comma = line.find(',', start);
                    fields.push_back(line.substr(
                        start, comma == std::string::npos ? comma : comma - start));
                    if (comma == std::string::npos) {
                        break;
                    }
                    start = comma + 1;
                }
                if (fields.size() != 6) {
                    throw std::runtime_error("expected six fields");
                }
                if (!is_identifier(fields[0]) || !is_identifier(fields[2])) {
                    throw std::runtime_error("invalid event_id or sku");
                }
                if ((!fields[3].empty() && !is_identifier(fields[3])) || (!fields[4].empty() && !is_identifier(fields[4]))) {
                    throw std::runtime_error("invalid warehouse");
                }
                const auto quantity = parse_positive_integer(fields[5], 1000000000LL, "qty");

                const bool valid_receive = fields[1] == "RECEIVE" && fields[3].empty() && !fields[4].empty();

                const bool valid_move = fields[1] == "MOVE" && !fields[3].empty() && !fields[4].empty() && fields[3] != fields[4];

                const bool valid_issue = fields[1] == "ISSUE" && !fields[3].empty() && fields[4].empty();

                if (!valid_receive && !valid_move && !valid_issue) {
                    throw std::runtime_error("invalid operation fields");
                }

                const Event event{fields[1], fields[2], fields[3], fields[4],
                                  fields[5]};
                const auto previous = seen_events.find(fields[0]);
                if (previous != seen_events.end()) {
                    const auto& old = previous->second;
                    if (old.operation != event.operation || old.sku != event.sku ||
                        old.from != event.from || old.to != event.to ||
                        old.quantity != event.quantity) {
                        throw std::runtime_error("conflicting event_id " + fields[0]);
                    }
                    ++report.duplicates;
                    continue;
                }

                if (fields[1] == "RECEIVE") {
                    const StockKey key{fields[4], fields[2]};
                    const auto current = balances[key];
                    if (current > config.max_stock - quantity) {
                        throw std::runtime_error("impossible operation " + fields[0] + ": stock limit exceeded");
                    }
                    balances[key] = current + quantity;
                } else if (fields[1] == "ISSUE") {
                    const StockKey key{fields[3], fields[2]};
                    if (balances[key] < quantity) {
                        throw std::runtime_error("impossible operation " + fields[0] + ": insufficient stock");
                    }
                    balances[key] -= quantity;
                } else {
                    const StockKey source{fields[3], fields[2]};
                    const StockKey destination{fields[4], fields[2]};
                    const auto source_balance = balances[source];
                    const auto destination_balance = balances[destination];
                    if (source_balance < quantity) {
                        throw std::runtime_error("impossible operation " + fields[0] + ": insufficient stock");
                    }
                    if (destination_balance > config.max_stock - quantity) {
                        throw std::runtime_error("impossible operation " + fields[0] + ": destination limit exceeded");
                    }
                    balances[source] = source_balance - quantity;
                    balances[destination] = destination_balance + quantity;
                }

                seen_events.emplace(fields[0], event);
                ++report.applied;
            } catch (const std::exception& error) {
                throw std::runtime_error("line " + std::to_string(line_number) + ": " + error.what());
            }
        }

        if (csv.bad()) {
            throw std::runtime_error("line " + std::to_string(line_number + 1) + ": read failure");
        }

        for (const auto& entry : balances) {
            if (entry.second > 0) {
                report.stock.push_back(
                    {entry.first.first, entry.first.second, entry.second});
                report.total_units += entry.second;
            }
        }
        return report;
}

std::string render_json(const Report& report) {
        std::ostringstream output;
        output << "{\n" << "  \"applied\": " << report.applied << ",\n" << "  \"duplicates\": " << report.duplicates << ",\n"
        << "  \"total_units\": " << report.total_units << ",\n" << "  \"stock\": [";

        for (std::size_t index = 0; index < report.stock.size(); ++index) {
            const auto& entry = report.stock[index];
            output << (index == 0 ? "\n" : ",\n") << "    {\"warehouse\": \"" << entry.warehouse << "\", \"sku\": \"" << entry.sku << "\", \"qty\": " << entry.qty << "}";
        }
        if (!report.stock.empty()) {
            output << '\n';
        }
        output << "  ]\n}\n";
        return output.str();
}

    int run_with_publisher(const std::filesystem::path& config_path, const std::filesystem::path& events_path, const std::filesystem::path& report_path, ReportPublisher& publisher, std::ostream& errors) {
        try {
            std::ifstream config_file(config_path, std::ios::binary);
            if (!config_file) {
                throw std::runtime_error(path_string(config_path) + ": cannot open configuration");
            }

            Config config{};
            try {
                config = read_config(config_file);
            } catch (const std::exception& error) {
                throw std::runtime_error(path_string(config_path) + ": " + error.what());
            }

            std::ifstream events_file(events_path, std::ios::binary);
            if (!events_file) {
                throw std::runtime_error(path_string(events_path) + ": cannot open events file");
            }

            Report report;
            try {
                report = replay(events_file, config);
            } catch (const std::exception& error) {
                throw std::runtime_error(path_string(events_path) + ": " + error.what());
            }

            try {
                publisher.publish(report_path, render_json(report));
            } catch (const std::exception& error) {
                throw std::runtime_error(path_string(report_path) + ": " + error.what());
            }
            return 0;
        } catch (const std::exception& error) {
            errors << "inventory: " << error.what() << '\n';
            return 1;
        }
}

    int run(const std::filesystem::path& config_path,
            const std::filesystem::path& events_path,
            const std::filesystem::path& report_path,
            std::ostream& errors) {
        FilePublisher publisher;
        return run_with_publisher(config_path, events_path, report_path, publisher,errors);
    }

}  // namespace inventory
