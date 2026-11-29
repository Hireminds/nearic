#include <assert.h>
#include <string.h>

#include "registration.h"

static bool parse(const char *json, nearic_registration_t *registration)
{
    cJSON *snapshot = cJSON_Parse(json);
    assert(snapshot != NULL);
    bool ok = nearic_registration_parse(snapshot, registration);
    cJSON_Delete(snapshot);
    return ok;
}

int main(void)
{
    nearic_registration_t view;
    assert(parse("{\"registrationStatus\":\"pending\",\"registrationCode\":null}", &view));
    assert(view.phase == NEARIC_REGISTRATION_WAITING);
    assert(parse("{\"registrationStatus\":\"pending\","
                 "\"registrationCode\":{\"value\":\"123456\",\"remainingSeconds\":30},"
                 "\"registrationCodeRevision\":\"revision-a\",\"bindingId\":null}", &view));
    assert(view.phase == NEARIC_REGISTRATION_CODE_READY);
    assert(strcmp(view.code, "123456") == 0);
    assert(strcmp(view.revision, "revision-a") == 0);
    nearic_registration_elapse(&view, 29);
    assert(view.phase == NEARIC_REGISTRATION_CODE_READY && view.remaining_seconds == 1);
    nearic_registration_elapse(&view, 1);
    assert(view.phase == NEARIC_REGISTRATION_CODE_EXPIRED && view.remaining_seconds == 0);
    assert(view.code[0] == '\0' && strcmp(view.revision, "revision-a") == 0);
    assert(parse("{\"registrationStatus\":\"pending\",\"registrationCode\":null,"
                 "\"registrationCodeRevision\":\"revision-a\"}", &view));
    assert(view.phase == NEARIC_REGISTRATION_CODE_EXPIRED);

    assert(parse("{\"registrationStatus\":\"pending\","
                 "\"registrationCode\":{\"value\":\"654321\",\"remainingSeconds\":3}}", &view));
    nearic_registration_elapse(&view, 3);
    assert(view.phase == NEARIC_REGISTRATION_WAITING && view.code[0] == '\0');

    assert(parse("{\"registrationStatus\":\"registered\",\"registrationCode\":null,"
                 "\"registrationCodeRevision\":null,\"bindingId\":null}", &view));
    assert(view.phase == NEARIC_REGISTRATION_REGISTERED && view.revision[0] == '\0');
    assert(parse("{\"registrationStatus\":\"registered\",\"bindingId\":\"binding-a\"}", &view));
    assert(view.phase == NEARIC_REGISTRATION_BOUND);

    assert(!parse("{\"registrationStatus\":\"registered\",\"registrationCode\":{\"value\":\"123456\"}}", &view));
    assert(view.phase == NEARIC_REGISTRATION_WAITING && view.code[0] == '\0');
    assert(!parse("{\"registrationStatus\":\"registered\",\"bindingId\":false}", &view));
    assert(!parse("{\"registrationStatus\":\"pending\",\"bindingId\":\"binding-a\"}", &view));
    assert(!parse("{\"registrationStatus\":\"pending\",\"registrationCodeRevision\":\"\"}", &view));
    assert(!parse("{\"registrationStatus\":\"pending\",\"registrationStatus\":\"registered\"}", &view));
    assert(!parse("{\"registrationStatus\":\"pending\","
                  "\"registrationCode\":{\"value\":\"123456\",\"value\":\"987654\",\"remainingSeconds\":30}}", &view));
    assert(!parse("{\"registrationStatus\":\"pending\","
                  "\"registrationCode\":{\"value\":\"123456\",\"remainingSeconds\":0}}", &view));
    assert(!parse("{\"registrationStatus\":\"pending\","
                  "\"registrationCode\":{\"value\":\"123456\",\"remainingSeconds\":2.5}}", &view));
    assert(!parse("{\"registrationStatus\":\"pending\","
                  "\"registrationCode\":{\"value\":\"123456\",\"remainingSeconds\":4294967296}}", &view));
    assert(!parse("{\"registrationStatus\":\"pending\","
                  "\"registrationCode\":{\"value\":\"12345678901234567\",\"remainingSeconds\":1}}", &view));
    return 0;
}
