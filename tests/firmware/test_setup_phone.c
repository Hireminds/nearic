#include "setup_phone.h"

#include <assert.h>

int main(void)
{
    const int64_t joined = INT64_C(4200000000);
    const int64_t deadline = joined + 35000000;
    assert(nearic_setup_phone_state(deadline, 0, deadline) == PHONE_DISCONNECTED);
    assert(nearic_setup_phone_state(deadline - 1, joined, 0) == PHONE_WAITING);
    assert(nearic_setup_phone_state(deadline, joined, 0) == PHONE_SHOW_ADDRESS);
    assert(nearic_setup_phone_state(deadline, joined, deadline) == PHONE_PAGE_ACTIVE);
    assert(nearic_setup_phone_state(deadline + 1000000, joined, deadline) == PHONE_PAGE_ACTIVE);
    assert(nearic_setup_phone_state(deadline + 5000000, joined, deadline) == PHONE_SHOW_ADDRESS);
    // A rapid reconnect must ignore the previous phone's recent request.
    assert(nearic_setup_phone_state(deadline + 2, deadline + 1, deadline) == PHONE_WAITING);
    return 0;
}
