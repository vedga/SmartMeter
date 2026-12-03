#include "storage.h"

static volatile bool s_paused;

void storage_pause(void)
{
    s_paused = true;
}

bool storage_is_paused(void)
{
    return s_paused;
}
