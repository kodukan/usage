// -----------------------------------------------------------------------------
//
// cli - command-line parsing, help text, and version.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#ifndef USAGE_CLI_H
#define USAGE_CLI_H

#include <stdbool.h>
#include <stdint.h>

// Version string shared by --help and --version.
#define USAGE_VERSION "1.0.0"

// The parsed command line. interval_seconds only matters in loop mode.
typedef struct CliOptions {
    bool loop;
    uint32_t interval_seconds;
    bool show_help;
    bool show_version;
} CliOptions;

// Parses the command line into options. Returns false on invalid input after
// printing the reason on stderr; the caller then exits without printing.
// --help and --version are reported through the options and never printed
// here, so that a later invalid argument can still fail the whole line.
bool parse_cli_args(int argc, char** argv, CliOptions* options);

// Prints the help text and the version, one line each.
void print_help(void);
void print_version(void);

#endif // USAGE_CLI_H