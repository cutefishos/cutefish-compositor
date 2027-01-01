// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <security/pam_appl.h>

namespace cutefish::auth {

enum HelperStatus {
    Authenticated = 0,
    Rejected = 1,
    FingerprintNoMatch = 2,
    ServiceUnavailable = 3,
};

constexpr HelperStatus passwordStatus(int result, bool answered)
{
    switch (result) {
    case PAM_SUCCESS:
        return answered ? Authenticated : Rejected;
    case PAM_AUTH_ERR:
    case PAM_USER_UNKNOWN:
    case PAM_MAXTRIES:
    case PAM_PERM_DENIED:
    case PAM_ACCT_EXPIRED:
    case PAM_NEW_AUTHTOK_REQD:
        return Rejected;
    default:
        return ServiceUnavailable;
    }
}

} // namespace cutefish::auth
