/* Copies the game's native data initializers into DS memory when their
 * module is loaded (see KHDAYS_DATA_INIT in compat/decomp_compat.h). The
 * entries are grouped by the linker between these two markers, in section
 * order ($a < $m < $z); it may pad between them with zeros, which is skipped. */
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
