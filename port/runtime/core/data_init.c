/* Copies the game's native data initializers into DS memory when their
 * module is loaded (see KHDAYS_DATA_INIT in compat/decomp_compat.h). The
 * entries are grouped by the linker between these two markers, in section
 * order ($a < $m < $z); zero-filled padding can only fall on record boundaries
 * while each record's size is a multiple of its alignment -- held to by the assert below,
 * so the walk never lands mid-record. */
#include "../../compat/decomp_compat.h"
#include "runtime.h"
#include "window.h"

#include <string.h>

#if defined(_WIN32)
#pragma section(".khdi$a", read, write)
#pragma section(".khdi$z", read, write)
__declspec(allocate(".khdi$a")) static struct khdays_data_init first_marker = {0, 0, 0, 0};
__declspec(allocate(".khdi$z")) static struct khdays_data_init last_marker = {0, 0, 0, 0};
#else
/* The build's linker fragment (port/CMakeLists.txt) keeps these and every .khdi$m record one run,
 * sentinels first and last; the iteration below skips whatever padding a linker leaves between. */
__attribute__((used, section(".khdi$a"), aligned(8))) static struct khdays_data_init first_marker = {0, 0, 0, 0};
__attribute__((used, section(".khdi$z"), aligned(8))) static struct khdays_data_init last_marker = {0, 0, 0, 0};
#endif

void khdays_overlay_started(int id);

/* The walk below steps one sizeof after another: the records pack contiguously (no padding a
 * stride would land mid-record in) only while each record's size is a multiple of its alignment. */
_Static_assert(sizeof(struct khdays_data_init) % 8 == 0,
               ".khdi$m records must pack one sizeof apart: data_init() walks them contiguously");

void khdays_data_init(int module)
{
    if (module >= 0) {
        khdays_overlay_started(module); /* an overlay: FS_StartOverlay (prepare.py HOOKS) */
    }
    for (const struct khdays_data_init *entry = &first_marker + 1; entry < &last_marker; ++entry) {
        if (entry->address != 0 && entry->module == module) {
            memcpy(KHDAYS_W(entry->address), entry->init, entry->size);
        }
    }
}
