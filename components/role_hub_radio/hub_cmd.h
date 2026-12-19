#pragma once

/**
 * @brief Parsing of the Pi's commands (the text between "@CC " and "*CRC").
 *
 * Kept free of ESP-IDF headers so the host test (docs/security/test_hub_cmd.cpp) checks the
 * same code against the exact lines careconnect_hub.py writes.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "hub_serial.h"

enum class HubCmdParse { COMMAND, PING, BAD };

/**
 * @param body  NUL-terminated command text, e.g. "LABEL F101 5 2 11 1 4D454449"
 * @param cmd   filled in on COMMAND
 * @param why   on BAD: a short reason for the log (may be nullptr)
 */
inline HubCmdParse hub_parse_command(const char *body, PiCommand *cmd, const char **why)
{
    unsigned a = 0, b = 0, c = 0, icon = 0, flags = 0, key = 0, ver = 0;
    char hex[2 * 12 + 2] = "";
    *cmd = {};
    if (why) *why = "unknown command";

    if (strcmp(body, "PING") == 0) {
        return HubCmdParse::PING;
    }
    // LABEL <relay> <key> <version> <icon> <flags> <name hex or ->   (order as careconnect_hub.py writes it)
    if (sscanf(body, "LABEL %x %u %u %u %u %25s", &a, &key, &ver, &icon, &flags, hex) == 6) {
        const size_t n = (strcmp(hex, "-") == 0) ? 0 : strlen(hex);
        if (key < 1 || key > 6 || ver == 0 || ver > 0xFFFF || icon > 0xFF || flags > 0xFF || n % 2 != 0 || n > 24) {
            if (why) *why = "bad LABEL fields";
            return HubCmdParse::BAD;
        }
        cmd->type     = PiCommand::LABEL;
        cmd->a        = static_cast<uint16_t>(a);
        cmd->b        = static_cast<uint16_t>(ver);    // PiCommand: LABEL b = version
        cmd->c        = static_cast<uint16_t>(key);    //            LABEL c = key
        cmd->label[0] = static_cast<uint8_t>(icon);
        cmd->label[1] = static_cast<uint8_t>(flags);
        for (size_t i = 0; i < n / 2; ++i) {
            char byte[3] = { hex[2 * i], hex[2 * i + 1], 0 };
            char *end = nullptr;
            cmd->label[2 + i] = static_cast<uint8_t>(strtoul(byte, &end, 16));
            if (end != byte + 2) {
                if (why) *why = "bad LABEL name";
                *cmd = {};
                return HubCmdParse::BAD;
            }
        }
        return HubCmdParse::COMMAND;
    }
    if (sscanf(body, "ACK %x %u %x", &a, &b, &c) == 3) {
        cmd->type = PiCommand::ACK;
    } else if (sscanf(body, "HBACK %x %u", &a, &b) == 2) {
        cmd->type = PiCommand::HBACK;
    } else if (sscanf(body, "CLEAR %x %x %u", &a, &b, &c) == 3) {
        cmd->type = PiCommand::CLEAR;
    } else {
        return HubCmdParse::BAD;
    }
    cmd->a = static_cast<uint16_t>(a);
    cmd->b = static_cast<uint16_t>(b);
    cmd->c = static_cast<uint16_t>(c);
    return HubCmdParse::COMMAND;
}
