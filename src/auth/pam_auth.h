// SPDX-License-Identifier: GPL-3.0-or-later
// Password check through PAM (the system's own: pam_unix, sssd, ...).
//
// Runs pam_authenticate and pam_acct_mgmt for the service; no PAM session
// is opened (that needs root, and the desktop already runs). Without root,
// pam_unix can check only the calling user's own password (through
// unix_chkpwd), which is what single-user mode needs.
#pragma once

#include <string>

#include "auth/auth.h"

namespace urdp {

class PamAuthenticator : public Authenticator
{
public:
    // confdir: a directory with the service file instead of /etc/pam.d
    // (tests); empty for the system's
    explicit PamAuthenticator(std::string service, std::string confdir = {})
        : service_(std::move(service)), confdir_(std::move(confdir))
    {
    }
    AuthOutcome check(const std::string& user, const std::string& password) override;

private:
    std::string service_;
    std::string confdir_;
};

// The account the server runs as.
std::string current_user();

}  // namespace urdp
