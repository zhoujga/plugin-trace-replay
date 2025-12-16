#include <iostream>
#include "plugin-trace-replay.h"

int main()
{
    std::cout << "version: "
        << plugin_trace_replay_version();

    return 0;
}
