/* Always-active test assertions.
 *
 * CHECK(expr) evaluates expr exactly once, in every build configuration
 * (including -DNDEBUG). On failure it reports the expression, file and line
 * and terminates the process with exit status 1, so no later step runs on a
 * failed prerequisite. Use it for anything with side effects; assert() is
 * not used in the tests. */
#ifndef STRATUMFS_CHECK_H
#define STRATUMFS_CHECK_H

#include <stdio.h>
#include <stdlib.h>

static void check_failed(const char *expr, const char *file, int line)
{
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expr);
    fflush(NULL);
    exit(1);
}

#define CHECK(expr) do { if (!(expr)) check_failed(#expr, __FILE__, __LINE__); } while (0)

#endif
