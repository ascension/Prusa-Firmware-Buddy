#include "temperature_command.h"
#include "json_parser.h"

#include <state/printer_state.hpp>
#include <common/marlin_client.hpp>

#include <algorithm>
#include <cstring>

namespace nhttp::printer {

using namespace handler;
using http::Status;
using json::Event;
using json::Type;
using marlin_server::CURRENT_TOOL;

namespace {
    struct ParsedTemps {
        // -1 if not set
        float bed = -1.0f;
        // up to a practical cap; will clamp by HOTENDS in application
        static const constexpr size_t MAX_TOOLS = 8;
        float tools[MAX_TOOLS];
        size_t tools_count = 0;
        bool turn_off_all_tools = false;
        bool turn_off_bed = false;

        ParsedTemps() { std::fill(std::begin(tools), std::end(tools), -1.0f); }
    };

    // Try to parse float from string_view
    bool parse_float(const char *begin, size_t len, float &out) {
        char tmp[32] = {0};
        const size_t n = std::min(len, sizeof(tmp) - 1);
        memcpy(tmp, begin, n);
        char *endptr = nullptr;
        out = strtof(tmp, &endptr);
        return endptr != tmp;
    }

    // Apply parsed temps safely via marlin_client
    Status apply(const TemperatureCommand::Schema schema, const ParsedTemps &p) {
        switch (schema) {
        case TemperatureCommand::Schema::OctoTool: {
            if (p.turn_off_all_tools) {
                // Turn off all known tools
                for (uint8_t i = 0; i < HOTENDS; ++i) {
                    marlin_client::set_target_nozzle(0.0f, i);
                }
                return Status::NoContent;
            }
            // Set provided tools
            for (uint8_t i = 0; i < std::min<size_t>(ParsedTemps::MAX_TOOLS, HOTENDS); ++i) {
                if (p.tools[i] >= 0.0f) {
                    marlin_client::set_target_nozzle(p.tools[i], i);
                }
            }
            return Status::NoContent;
        }
        case TemperatureCommand::Schema::OctoBed: {
            if (p.turn_off_bed) {
                marlin_client::set_target_bed(0.0f);
                return Status::NoContent;
            }
            if (p.bed >= 0.0f) {
                marlin_client::set_target_bed(p.bed);
                return Status::NoContent;
            }
            return Status::BadRequest;
        }
        case TemperatureCommand::Schema::V1: {
            if (p.bed >= 0.0f) {
                marlin_client::set_target_bed(p.bed);
            }
            for (uint8_t i = 0; i < std::min<size_t>(ParsedTemps::MAX_TOOLS, HOTENDS); ++i) {
                if (p.tools[i] >= 0.0f) {
                    marlin_client::set_target_nozzle(p.tools[i], i);
                }
            }
            return Status::NoContent;
        }
        }
        return Status::BadRequest;
    }
}

void TemperatureCommand::step(std::string_view input, bool terminated_by_client, uint8_t *, size_t, Step &out) {
    if (content_length > buffer.size()) {
        out = Step { 0, 0, StatusPage(Status::PayloadTooLarge, StatusPage::CloseHandling::ErrorClose, json_errors) };
        return;
    }

    const size_t rest = content_length - buffer_used;
    const size_t to_read = std::min(input.size(), rest);
    memcpy(buffer.data() + buffer_used, input.data(), to_read);
    buffer_used += to_read;

    if (content_length > buffer_used) {
        if (terminated_by_client) {
            out = Step { to_read, 0, StatusPage(Status::BadRequest, StatusPage::CloseHandling::ErrorClose, json_errors, std::nullopt, "Truncated request") };
        } else {
            out = Step { to_read, 0, Continue() };
        }
        return;
    }

    out = Step { to_read, 0, process() };
}

StatusPage TemperatureCommand::process() {
    ParsedTemps parsed;

    const auto parse_result = parse_command(reinterpret_cast<char *>(buffer.data()), buffer_used, [&](const Event &event) {
        // Octo schemas expect a top-level depth of 1; V1 allows flat fields
        if (event.type == Type::String && event.depth == 1) {
            const auto &key = event.key.value();
            const auto &val = event.value.value();
            if (schema == Schema::OctoTool && key == "command") {
                if (val == "off") parsed.turn_off_all_tools = true;
            } else if (schema == Schema::OctoBed && key == "command") {
                if (val == "off") parsed.turn_off_bed = true;
            }
        } else if (event.type == Type::Number && event.depth == 1) {
            const auto &key = event.key.value();
            float f;
            if (schema == Schema::OctoBed && key == "target") {
                if (parse_float(event.value.begin(), event.value.size(), f)) parsed.bed = f;
            }
            if (schema == Schema::V1) {
                if (key == "bed") {
                    if (parse_float(event.value.begin(), event.value.size(), f)) parsed.bed = f;
                } else if (key.size() >= 5 && strncmp(key.begin(), "tool", 4) == 0) {
                    // toolN numeric form
                    int idx = key[4] - '0';
                    if (idx >= 0 && idx < (int)ParsedTemps::MAX_TOOLS) {
                        if (parse_float(event.value.begin(), event.value.size(), f)) parsed.tools[idx] = f;
                        parsed.tools_count = std::max(parsed.tools_count, (size_t)(idx + 1));
                    }
                }
            }
        } else if (event.type == Type::Number && event.depth == 2) {
            // Octo tool targets: { "targets": { "tool0": 200 } }
            const auto &parent = event.parent.value();
            const auto &key = event.key.value();
            if (schema == Schema::OctoTool && parent == "targets" && key.size() >= 5 && strncmp(key.begin(), "tool", 4) == 0) {
                int idx = key[4] - '0';
                float f;
                if (idx >= 0 && idx < (int)ParsedTemps::MAX_TOOLS && parse_float(event.value.begin(), event.value.size(), f)) {
                    parsed.tools[idx] = f;
                    parsed.tools_count = std::max(parsed.tools_count, (size_t)(idx + 1));
                }
            }
        } else if (event.type == Type::ArrayNumber && event.depth == 1) {
            // V1 array form: { "tools": [200, 205, ...] }
            const auto &key = event.key.value();
            if (schema == Schema::V1 && key == "tools") {
                // Values are provided one by one as separate events; parser aggregates with same key
                float f;
                if (parse_float(event.value.begin(), event.value.size(), f)) {
                    if (parsed.tools_count < ParsedTemps::MAX_TOOLS) {
                        parsed.tools[parsed.tools_count++] = f;
                    }
                }
            }
        }
    });

    switch (parse_result) {
    case json::JsonParseResult::ErrMem:
        return StatusPage(Status::PayloadTooLarge, can_keep_alive ? StatusPage::CloseHandling::KeepAlive : StatusPage::CloseHandling::Close, json_errors, std::nullopt, "Too many JSON tokens");
    case json::JsonParseResult::ErrReq:
        return StatusPage(Status::BadRequest, can_keep_alive ? StatusPage::CloseHandling::KeepAlive : StatusPage::CloseHandling::Close, json_errors, std::nullopt, "Couldn't parse JSON");
    case json::JsonParseResult::Ok:
        break;
    }

    const Status res = apply(schema, parsed);
    return StatusPage(res, can_keep_alive ? StatusPage::CloseHandling::KeepAlive : StatusPage::CloseHandling::Close, json_errors);
}

} // namespace nhttp::printer


