/* RSX_UPSCALE's rules (rsxc_up_rules.h): when a batch waits for the render targets, which pairs of sizes an upscaler
 * is asked for, and the [UPSCALE] line that says DLSS is back. No renderer or GPU.
 *   cmake --build build --target test_rsx_up_rules && ctest --test-dir build -R rsx_up_rules
 */
#include <assert.h>
#include <stdio.h>

#include "rsxc_up_rules.h"

int main(void)
{
    /* the window goes from 2434x1369 to 1280x720 at 67%: the display buffers first, the targets a batch later */
    assert(!up_rule_settled(1, 127, 67));   /* that batch: targets at the old scale, no upscaler */
    assert(up_rule_settled(1, 67, 67));     /* the next */
    assert(up_rule_settled(0, 127, 0));     /* off */
    assert(up_rule_settled(1, 100, 0));     /* the UI's size not known yet */

    /* the stale pair of that batch (1626x914 into 1280x720) is never made; the settled one is */
    assert(!up_rule_sizes_ok(1626, 914, 1280, 720));
    assert(!up_rule_sizes_ok(1280, 800, 1280, 720));
    assert(up_rule_sizes_ok(858, 482, 1280, 720));
    assert(up_rule_sizes_ok(1280, 720, 1280, 720));   /* DLAA */
    assert(!up_rule_sizes_ok(0, 0, 1280, 720));

    /* the line: said once per state, and "again" when only "cannot run" -> "can" */
    UpLine l = {0};
    int again;
    assert(up_rule_line(&l, 5, 67, 1626, 914, 2434, 1369, 1, &again) && !again);
    assert(!up_rule_line(&l, 5, 67, 1626, 914, 2434, 1369, 1, &again));
    assert(up_rule_line(&l, 5, 67, 858, 482, 1280, 720, 0, &again) && !again);   /* a failed feature: TAA */
    assert(!up_rule_line(&l, 5, 67, 858, 482, 1280, 720, 0, &again));            /* (still, not said again) */
    assert(up_rule_line(&l, 5, 67, 858, 482, 1280, 720, 1, &again) && again);    /* DLSS is back at the same sizes */
    assert(!up_rule_line(&l, 5, 67, 858, 482, 1280, 720, 1, &again));
    assert(up_rule_line(&l, 5, 67, 1715, 965, 2560, 1440, 1, &again) && !again); /* a new size is a new line */
    assert(up_rule_line(&l, 4, 67, 1715, 965, 2560, 1440, 1, &again) && !again); /* so is another engine */
    printf("rsx_up_rules: ok\n");
    return 0;
}
