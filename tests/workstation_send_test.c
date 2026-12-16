#include <assert.h>
#include "../main/workstation_send.h"

int main(void)
{
    const char *id = "1797240600000-0123456789abcdef0123456789abcdef";
    const char *other = "1797240600001-0123456789abcdef0123456789abcdef";
    assert(operation_id_valid(id) && operation_id_valid(other));
    assert(!operation_id_valid(NULL) && !operation_id_valid(""));
    assert(!operation_id_valid("1797240600000-0123456789abcdef0123456789abcdeG"));
    assert(!operation_id_valid("179724060000x-0123456789abcdef0123456789abcdef"));
    char saved[REQUEST_ID_CAPACITY] = {0};
    send_gate_t gate = {.seq = 1};
    // A timeout during context refresh must prevent the late worker from sending.
    assert(!send_close(&gate, 1, saved));
    assert(!send_publish(&gate, 1, id));
    gate = (send_gate_t){.seq = 2};
    assert(!send_publish(&gate, 1, id));
    assert(!send_publish(&gate, 2, ""));
    assert(send_publish(&gate, 2, id));
    assert(!send_publish(&gate, 2, other));
    assert(!send_close(&gate, 1, saved));
    assert(send_close(&gate, 2, saved));
    assert(!strcmp(saved, id));
    assert(!send_publish(&gate, 2, id));

    assert(send_outcome(saved, NULL, NULL) == SEND_UNKNOWN);
    assert(send_outcome(saved, id, NULL) == SEND_UNKNOWN);
    assert(send_outcome(saved, other, "accepted") == SEND_UNKNOWN);
    assert(send_outcome(saved, id, "unknown") == SEND_UNKNOWN);
    assert(send_outcome(saved, id, "completed") == SEND_UNKNOWN);
    assert(send_outcome(saved, id, "accepted") == SEND_ACCEPTED);
    assert(send_outcome(saved, id, "failed") == SEND_FAILED);
    return 0;
}
