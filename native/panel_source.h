#ifndef PANEL_SOURCE_H
#define PANEL_SOURCE_H
#include <stdbool.h>

typedef enum {
    PANEL_SOURCE_BLUETOOTH, PANEL_SOURCE_AUX,
    PANEL_SOURCE_LOCAL, PANEL_SOURCE_NETWORK
} panel_source_target;

typedef enum {
    PANEL_SOURCE_READY, PANEL_SOURCE_STOP_FAILED, PANEL_SOURCE_BT_FAILED,
    PANEL_SOURCE_OUTPUT_FAILED
} panel_source_result;

typedef struct {
    bool (*stop_network)(void);
    void (*stop_local)(void);
    bool (*gate_bluetooth)(bool enabled);
    bool (*select_output)(bool aux);
} panel_source_ops;

/* Stop competing owners BEFORE enabling the new output. For a network
 * source already playing, the backend owns its own replacement queue. */
static inline panel_source_result panel_source_prepare(panel_source_target target,
                                                        const panel_source_ops *ops)
{
    if (target != PANEL_SOURCE_BLUETOOTH && !ops->gate_bluetooth(false))
        return PANEL_SOURCE_BT_FAILED;
    if (target != PANEL_SOURCE_NETWORK && !ops->stop_network())
        return PANEL_SOURCE_STOP_FAILED;
    if (target != PANEL_SOURCE_LOCAL) ops->stop_local();
    if (!ops->select_output(target == PANEL_SOURCE_AUX))
        return PANEL_SOURCE_OUTPUT_FAILED;
    if (target == PANEL_SOURCE_BLUETOOTH && !ops->gate_bluetooth(true))
        return PANEL_SOURCE_BT_FAILED;
    return PANEL_SOURCE_READY;
}
#endif
