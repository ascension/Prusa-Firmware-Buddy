#pragma once

#include "status_page.h"

#include <cstddef>
#include <array>

namespace nhttp::printer {

// Parses JSON body and sets temperatures through marlin_client.
// Supports multiple schemas:
// - OctoTool:  POST /api/printer/tool   {"command":"target","targets":{"tool0":200,...}} or {"command":"off"}
// - OctoBed:   POST /api/printer/bed    {"command":"target","target":60} or {"command":"off"}
// - V1:        PUT  /api/v1/temperature accepts {"bed":60, "tools":[200,205,...], "tool0":200, "tool1":205, ...}
class TemperatureCommand {
public:
    enum class Schema {
        OctoTool,
        OctoBed,
        V1,
    };

private:
    static const constexpr size_t BUFFER_LEN = 256;
    std::array<uint8_t, BUFFER_LEN> buffer {};
    size_t buffer_used = 0;
    size_t content_length;
    bool can_keep_alive;
    bool json_errors;
    Schema schema;

    handler::StatusPage process();

public:
    TemperatureCommand(size_t content_length, bool can_keep_alive, bool json_errors, Schema schema)
        : content_length(content_length)
        , can_keep_alive(can_keep_alive)
        , json_errors(json_errors)
        , schema(schema) {}

    bool want_read() const { return true; }
    bool want_write() const { return false; }

    void step(std::string_view input, bool terminated_by_client, uint8_t *, size_t, handler::Step &out);
};

} // namespace nhttp::printer


