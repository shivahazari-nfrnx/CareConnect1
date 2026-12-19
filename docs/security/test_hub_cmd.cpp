// Host test for the hub radio's parsing of Pi commands (components/role_hub_radio/hub_cmd.h).
// The LABEL lines are exactly what careconnect_hub.py label_command() writes (see its unit test).
// From the project folder:
//   g++ -std=c++17 -Wall -Wextra -I components/role_hub_radio docs/security/test_hub_cmd.cpp -o thc && ./thc
#include <cstdio>
#include <cstring>

#include "hub_cmd.h"

static int s_fail = 0, s_checks = 0;
#define CHECK(cond) do { s_checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); s_fail++; } } while (0)

int main()
{
    PiCommand c;
    const char *why = nullptr;

    // LABEL <relay> <key> <version> <icon> <flags> <name>: key and version must not be swapped
    CHECK(hub_parse_command("LABEL F501 5 7 5 1 5741544552", &c, &why) == HubCmdParse::COMMAND);
    CHECK(c.type == PiCommand::LABEL && c.a == 0xF501);
    CHECK(c.c == 5);                                  // key
    CHECK(c.b == 7);                                  // version
    CHECK(c.label[0] == 5 && c.label[1] == 1 && memcmp(c.label + 2, "WATER", 5) == 0 && c.label[7] == 0);

    CHECK(hub_parse_command("LABEL F101 5 2 11 1 4D454449", &c, &why) == HubCmdParse::COMMAND);
    CHECK(c.c == 5 && c.b == 2 && c.label[0] == 11 && memcmp(c.label + 2, "MEDI", 4) == 0);

    CHECK(hub_parse_command("LABEL F501 6 7 0 0 4B45592036", &c, &why) == HubCmdParse::COMMAND);
    CHECK(c.c == 6 && c.b == 7 && c.label[1] == 0);
    CHECK(hub_parse_command("LABEL F501 3 65535 7 3 -", &c, &why) == HubCmdParse::COMMAND);
    CHECK(c.c == 3 && c.b == 65535 && c.label[2] == 0);
    CHECK(hub_parse_command("LABEL F501 3 1 7 3 414243444546474849504A4B", &c, &why) == HubCmdParse::COMMAND);  // 12 letters

    // Rejected
    CHECK(hub_parse_command("LABEL F501 7 2 0 0 41", &c, &why) == HubCmdParse::BAD);      // key 7
    CHECK(hub_parse_command("LABEL F501 0 2 0 0 41", &c, &why) == HubCmdParse::BAD);      // key 0
    CHECK(hub_parse_command("LABEL F501 5 0 0 0 41", &c, &why) == HubCmdParse::BAD);      // version 0
    CHECK(hub_parse_command("LABEL F501 5 2 0 0 414", &c, &why) == HubCmdParse::BAD);     // odd hex
    CHECK(hub_parse_command("LABEL F501 5 2 0 0 4G", &c, &why) == HubCmdParse::BAD);      // not hex
    CHECK(hub_parse_command("LABEL F501 5 2 0 0 41424344454647484950514A4B", &c, &why) == HubCmdParse::BAD);  // 13
    CHECK(hub_parse_command("LABEL F501 5 2 300 0 41", &c, &why) == HubCmdParse::BAD);    // icon > 255
    CHECK(hub_parse_command("LABEL F501 5 2", &c, &why) == HubCmdParse::BAD);             // short

    // The other commands are unchanged
    CHECK(hub_parse_command("ACK 0201 123 F201", &c, &why) == HubCmdParse::COMMAND);
    CHECK(c.type == PiCommand::ACK && c.a == 0x0201 && c.b == 123 && c.c == 0xF201);
    CHECK(hub_parse_command("HBACK F201 17", &c, &why) == HubCmdParse::COMMAND);
    CHECK(c.type == PiCommand::HBACK && c.a == 0xF201 && c.b == 17);
    CHECK(hub_parse_command("CLEAR F201 0201 2", &c, &why) == HubCmdParse::COMMAND);
    CHECK(c.type == PiCommand::CLEAR && c.a == 0xF201 && c.b == 0x0201 && c.c == 2);
    CHECK(hub_parse_command("CLEAR F201 0 0", &c, &why) == HubCmdParse::COMMAND && c.b == 0 && c.c == 0);
    CHECK(hub_parse_command("PING", &c, &why) == HubCmdParse::PING);
    CHECK(hub_parse_command("REBOOT", &c, &why) == HubCmdParse::BAD);

    printf("%s: %d checks, %d failed\n", s_fail ? "FAILED" : "ALL PASSED", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
