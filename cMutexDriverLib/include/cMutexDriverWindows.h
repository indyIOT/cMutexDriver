/*********************************************************************
 * @file cMutexDriverWindows.h
 * @brief Private: the one place the mutex driver includes <windows.h>
 *        (MUTEX_BACKEND_WIN32 only). Include it after commonTypes.h.
 * @note Two problems with <windows.h> are handled here, which is why it's
 *       kept out of the public cMutexDriverPub.h:
 *        - winerror.h #defines ERROR_INVALID_PARAMETER, ERROR_BUFFER_OVERFLOW,
 *          ERROR_INVALID_STATE, ERROR_TIMEOUT and ERROR_ALREADY_INITIALIZED
 *          as macros with Windows' own values (87, 111, 5023, 1460, 1247).
 *          From that point on those names stop meaning commonTypes.h's
 *          eCommonErrorCodes_t values (1, 3, 6, 7, 11), so a driver would
 *          silently return the wrong codes. They're #undef'd straight after.
 *        - Without WIN32_LEAN_AND_MEAN it drags in the COM/OLE headers, which
 *          #define THIS -- clobbering the driver's own THIS pointer.
 * @author Anthony Garza
 * @copyright All rights reserved 2026
 *********************************************************************/
#ifndef C_MUTEX_DRIVER_WINDOWS_H
#define C_MUTEX_DRIVER_WINDOWS_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* Back to commonTypes.h's eCommonErrorCodes_t meanings. */
#undef ERROR_INVALID_PARAMETER
#undef ERROR_BUFFER_OVERFLOW
#undef ERROR_INVALID_STATE
#undef ERROR_TIMEOUT
#undef ERROR_ALREADY_INITIALIZED

#endif /* C_MUTEX_DRIVER_WINDOWS_H */
