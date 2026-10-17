"""Exercise the actual SUBE writer and transaction engine after a committed write."""

import subprocess
import tempfile
import unittest
from pathlib import Path

from controller_glue_source import functions

PROJECT = Path(__file__).resolve().parent.parent


class SubeUncertainCompletionTests(unittest.TestCase):
    def test_committed_write_failed_readback_blocks_retry_without_replay(self):
        source = (PROJECT / "production/policy_kernel.c").read_text()
        writer = functions(source, ("write_sube",))
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "profile_transaction.h"
typedef uint64_t u64;
typedef uint32_t u32;
struct acpi_generic_address {
    unsigned int space_id, bit_width, access_width;
    u64 address;
};
#define ACPI_ADR_SPACE_SYSTEM_MEMORY 0
#define ACPI_FAILURE(status) ((status) != 0)
static unsigned int nvs = 1, reads, writes, acquires, releases, fields, commands;
static int held, performance, fcmo;
static int sube_provenance(void) { return 0; }
static int field(const char *name, unsigned int *value)
{
    assert(!held && !strcmp(name, "\\SUBE"));
    fields++;
    *value = nvs;
    return 0;
}
static int acpi_acquire_global_lock(unsigned int timeout, u32 *lock)
{
    assert(!held && timeout == 5000);
    held = 1; acquires++; *lock = 123;
    return 0;
}
static void acpi_release_global_lock(u32 lock)
{
    assert(held && lock == 123);
    held = 0; releases++;
}
static void address_check(struct acpi_generic_address *gas)
{
    assert(held && gas->space_id == ACPI_ADR_SPACE_SYSTEM_MEMORY);
    assert(gas->address == 0x4190D2A7ULL && gas->bit_width == 8 && gas->access_width == 1);
}
static int acpi_read(u64 *raw, struct acpi_generic_address *gas)
{
    address_check(gas);
    reads++;
    if (reads == 2) return 1; /* The write committed; its readback fails. */
    *raw = nvs;
    return 0;
}
static int acpi_write(u64 value, struct acpi_generic_address *gas)
{
    address_check(gas);
    assert(value == 0);
    writes++; nvs = value;
    return 0;
}
"""
        tail = r"""
static int sample(void *context, struct tb21j8_policy *policy)
{
    assert(!held);
    *policy = (struct tb21j8_policy){
        .fcmo = fcmo, .sube = nvs, .function = performance ? 11 : 0,
        .mode = performance ? 2 : 15, .flags = performance ? 0x801 : 1,
        .smmc = performance ? 2 : 15,
    };
    return 0;
}
static int command(void *context, unsigned int value)
{
    commands++;
    assert(performance && value == 0x000f0001U);
    fcmo = nvs ? 11 : 1;
    return 0;
}
int main(void)
{
    for (performance = 0; performance <= 1; performance++) {
    nvs = 1; reads = writes = acquires = releases = fields = commands = 0;
    fcmo = performance ? 11 : 0;
    struct tb21j8_profile_transaction transaction = {
        .read = sample, .command = command, .sube = write_sube,
    };
    struct tb21j8_profile_request request = {
        .base = TB21J8_REQUEST_BASE_KEEP, .intelligent = -1, .sube = 0,
    };
    assert(tb21j8_profile_request_apply(&transaction, &request) == -EIO);
    assert(nvs == 0 && writes == 1 && reads == 2);
    assert(acquires == 1 && releases == 1 && !held && fields == 1);
    assert(transaction.dirty && transaction.operation_error == -EIO);
    assert(transaction.observed_valid && transaction.observed.sube == 0);
    assert(transaction.recovery_error == -EUCLEAN && commands == 0);
    assert(tb21j8_profile_request_apply(&transaction, &request) == -EBUSY);
    assert(writes == 1 && reads == 2 && acquires == 1 && releases == 1);
    assert(nvs == 0 && commands == 0 && transaction.dirty);
    if (performance) {
        struct tb21j8_profile_request recovery = {
            .base = TB21J8_REQUEST_BASE_KEEP, .intelligent = -1, .sube = -1,
            .recover = 1,
        };
        assert(fcmo == 11);
        assert(tb21j8_profile_reconcile(&transaction) == 0);
        assert(tb21j8_profile_request_apply(&transaction, &request) == -EUCLEAN);
        assert(commands == 0 && writes == 1);
        assert(tb21j8_profile_request_apply(&transaction, &recovery) == 0);
        assert(commands == 1 && writes == 1 && fcmo == 1 && !transaction.dirty);
        request.base = TB21J8_PROFILE_BALANCED_PERFORMANCE;
        assert(tb21j8_profile_request_apply(&transaction, &request) == 0);
        assert(commands == 1 && writes == 1);
    }
    }
    puts("PASS: committed SUBE write, failed readback, dirty recovery, retry blocked; writes=1 rollback=0");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="tb21j8-sube-") as directory:
            test = Path(directory) / "test.c"
            executable = Path(directory) / "test"
            test.write_text(harness + writer + tail)
            subprocess.run(
                [
                    "cc",
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wno-unused-parameter",
                    "-fsanitize=address,undefined",
                    "-g",
                    "-I",
                    str(PROJECT / "production"),
                    str(test),
                    str(PROJECT / "production/policy.c"),
                    str(PROJECT / "production/profile_transaction.c"),
                    "-o",
                    str(executable),
                ],
                check=True,
            )
            result = subprocess.run(
                [str(executable)],
                check=True,
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertIn("writes=1 rollback=0", result.stdout)
            print(result.stdout.strip())


if __name__ == "__main__":
    unittest.main()
