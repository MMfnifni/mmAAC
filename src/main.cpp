#include "command_line.hpp"
#include <cstdio>
#include <exception>

int wmain(int argc, wchar_t** argv) {
    mmAAC::banner();
    try {
        mmAAC::Options options;
        if (!mmAAC::parse_options({argv, static_cast<std::size_t>(argc)}, options)) return 0;
        mmAAC::validate(options);
        return mmAAC::encode(options);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "mmAAC error: %s\n", error.what());
        return 1;
    }
}
