// -----------------------------------------------------------------------------
//
// cli - command-line parsing, help text, and version.
//
// MIT License. See the LICENSE file for details.
//
// -----------------------------------------------------------------------------

#include "cli.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Default refresh interval in loop mode, and the accepted --interval range
// in seconds. The upper bound keeps the millisecond conversion inside 32 bits.
#define DEFAULT_INTERVAL_SECONDS 2
#define MIN_INTERVAL_SECONDS     1
#define MAX_INTERVAL_SECONDS     86400

// -----------------------------------------------------------------------------
// Command-line argument parsing. The tool takes no positional arguments; the
// supported options are -l/--loop, -i/--interval, -h/--help, and -v/--version.
// Parsing is hand-rolled because getopt_long is missing on Windows and the
// BSD getopt on macOS differs from the glibc one.
// -----------------------------------------------------------------------------

// Parses a refresh interval given as a whole number of seconds. Returns false
// when the text is not a number inside the accepted range; the strtol
// clamping on overflow is caught by the range check, so errno is not read.
static bool parse_interval_seconds(const char* text, uint32_t* seconds)
{
    char* end_pointer = NULL;
    long value = 0;

    if ((text == NULL) || (text[0] == '\0')) return false;

    value = strtol(text, &end_pointer, 10);

    if ((end_pointer == text) || (*end_pointer != '\0')) return false;
    if ((value < MIN_INTERVAL_SECONDS) || (value > MAX_INTERVAL_SECONDS)) return false;

    *seconds = (uint32_t)value;
    return true;
}

// Prints the reason an interval was rejected, the accepted range, and the
// help hint on stderr.
static void report_bad_interval(const char* value_text, const char* option_name)
{
    fprintf(stderr, "usage: invalid interval '%s' for option '%s'\n", value_text, option_name);
    fprintf(stderr, "expected a whole number of seconds between %d and %d\n", MIN_INTERVAL_SECONDS, MAX_INTERVAL_SECONDS);
    fprintf(stderr, "Try 'usage --help' for more information.\n");
}

bool parse_cli_args(int argc, char** argv, CliOptions* options)
{
    int index = 1;

    options->loop = false;
    options->interval_seconds = DEFAULT_INTERVAL_SECONDS;
    options->show_help = false;
    options->show_version = false;

    while (index < argc)
    {
        const char* argument = argv[index];

        if ((strcmp(argument, "--help") == 0) || (strcmp(argument, "-h") == 0))
        {
            options->show_help = true;
        }
        else if ((strcmp(argument, "--version") == 0) || (strcmp(argument, "-v") == 0))
        {
            options->show_version = true;
        }
        else if ((strcmp(argument, "--loop") == 0) || (strcmp(argument, "-l") == 0))
        {
            options->loop = true;
        }
        else if ((strcmp(argument, "--interval") == 0) || (strcmp(argument, "-i") == 0))
        {
            // The value sits in the next argument.
            if ((index + 1) >= argc)
            {
                fprintf(stderr, "usage: option '%s' requires a value\n", argument);
                fprintf(stderr, "Try 'usage --help' for more information.\n");
                return false;
            }

            if (parse_interval_seconds(argv[index + 1], &options->interval_seconds) == false)
            {
                report_bad_interval(argv[index + 1], argument);
                return false;
            }

            index += 1; // The bump below moves past the value argument as well.
        }
        else if (strncmp(argument, "--interval=", 11) == 0)
        {
            if (parse_interval_seconds(argument + 11, &options->interval_seconds) == false)
            {
                report_bad_interval(argument + 11, "--interval");
                return false;
            }
        }
        else if ((strncmp(argument, "-i", 2) == 0) && (argument[2] != '\0'))
        {
            // Attached value, as in -i5.
            if (parse_interval_seconds(argument + 2, &options->interval_seconds) == false)
            {
                report_bad_interval(argument + 2, argument);
                return false;
            }
        }
        else if (argument[0] == '-')
        {
            fprintf(stderr, "usage: unrecognized option '%s'\n", argument);
            fprintf(stderr, "Try 'usage --help' for more information.\n");
            return false;
        }
        else
        {
            fprintf(stderr, "usage: unexpected argument '%s'\n", argument);
            fprintf(stderr, "Try 'usage --help' for more information.\n");
            return false;
        }

        ++index;
    }

    return true;
}

void print_help(void)
{
    printf("usage %s\n", USAGE_VERSION);
    printf("\n");
    printf("Prints GPU (NVIDIA, AMD, Intel) and system statistics, similar to\n");
    printf("nvidia-smi. Without --loop the statistics are printed once; with\n");
    printf("--loop they are printed repeatedly until interrupted (Ctrl+C).\n");
    printf("\n");
    printf("Output fields: GPU usage, power and temperature, VRAM, CPU usage,\n");
    printf("system RAM, and the process using the most RAM. When no supported\n");
    printf("GPU is found, the GPU fields show N/A.\n");
    printf("\n");
    printf("Options:\n");
    printf("  -l, --loop            print the statistics repeatedly until interrupted\n");
    printf("  -i, --interval SEC    seconds between prints in loop mode (default: %d)\n", DEFAULT_INTERVAL_SECONDS);
    printf("  -h, --help            show this help text and exit\n");
    printf("  -v, --version         show the version and exit\n");
    printf("\n");
    printf("Platforms: Windows, Linux, macOS.\n");
    printf("\n");
    printf("Note: NVIDIA GPUs are supported through the NVML library, AMD\n");
    printf("GPUs through the kernel driver's sysfs interface on Linux and\n");
    printf("through the AMD Display Library on Windows, and Intel GPUs\n");
    printf("through the i915 sysfs interface on Linux. Vendor libraries are\n");
    printf("loaded dynamically at runtime.\n");
}

void print_version(void)
{
    printf("usage %s\n", USAGE_VERSION);
}