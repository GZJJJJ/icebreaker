#include <assert.h>
#include <stdio.h>
#include "gateway_discovery.h"
#include "wifi_scan_status.h"

#define CHECK(data, port) assert(discovery_reply_port(data, sizeof(data) - 1) == (port))

int main(void)
{
    CHECK("ICEBREAKER_GATEWAY_1 8765", 8765);
    CHECK("ICEBREAKER_GATEWAY_1 65535", 65535);
    CHECK("ICEBREAKER_GATEWAY_1 65536", 0);
    CHECK("ICEBREAKER_GATEWAY_1 0", 0);
    CHECK("ICEBREAKER_GATEWAY_1 ", 0);
    CHECK("ICEBREAKER_GATEWAY_1 8\0x", 0);
    CHECK("ICEBREAKER_GATEWAY_1 42\n", 0);
    CHECK("OTHER 8765", 0);
    assert(wifi_candidate_score("copper", "copper") == 5);
    assert(wifi_candidate_score("CoPpEr", "copper") == 4);
    assert(wifi_candidate_score("Cooper", "copper") == 3);
    assert(wifi_candidate_score("Cooper的iPhone", "copper") == 1);
    assert(wifi_candidate_score("copper iPhone", "copper") == 2);
    assert(wifi_candidate_score("Other AP", "copper") == 0);
    assert(wifi_candidate_score("cooper", "Other AP") == 0);
    puts("PASS: discovery port and malformed datagrams");
}
