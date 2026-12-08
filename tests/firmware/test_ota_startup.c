#include <assert.h>

#include "ota_startup.h"

int main(void)
{
    nearic_startup_check_t check;
    const int64_t start = 4100000;
    nearic_startup_begin(&check, start);
    assert(!nearic_startup_expired(&check, start + 16000000));
    assert(!nearic_startup_expired(&check, start + 59999999));
    assert(nearic_startup_claim(&check)); // Confirmation immediately before expiry.
    assert(nearic_startup_expired(&check, start + 60000000));
    assert(!nearic_startup_claim(&check)); // A queued timeout cannot restart.

    nearic_startup_begin(&check, start);
    assert(nearic_startup_expired(&check, start + 60000000));
    assert(nearic_startup_claim(&check)); // Timer wins while local checks are in progress.
    assert(!nearic_startup_claim(&check));

    nearic_startup_begin(&check, start);
    assert(!nearic_startup_expired(&check, start));
    assert(nearic_startup_claim(&check)); // Immediate success or local failure.
    assert(!nearic_startup_claim(&check));
    return 0;
}
