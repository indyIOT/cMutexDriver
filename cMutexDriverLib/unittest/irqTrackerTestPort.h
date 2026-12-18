/** ***********************************************
 * @file irqTrackerTestPort.h (unit tests only)
 * @brief AG_PORT_HEADER for cMutexDriverCustomBackendTest: runs the IRQ
 *        tracker as a two-core part, with the "current core" picked by the
 *        test (gIrqTestCurrentCore), so the per-core rows can be tested on
 *        a desktop machine.
 * @author Anthony Garza
 * @copyright All rights reserved 2026
*************************************************/
#ifndef IRQ_TRACKER_TEST_PORT_H
#define IRQ_TRACKER_TEST_PORT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/** @brief Which core the tracker thinks it's on. Defined in the test file. */
extern volatile uint32_t gIrqTestCurrentCore;
#ifdef __cplusplus
}
#endif

/* Lets the test file know it's built with this port. */
#define IRQ_TRACKER_TEST_PORT               1

#define IRQ_TRACKER_PER_THREAD              DEF_FALSE
#define IRQ_TRACKER_CORE_COUNT              2U
#define IRQ_TRACKER_CURRENT_CORE()          ( gIrqTestCurrentCore )

#endif /* IRQ_TRACKER_TEST_PORT_H */
