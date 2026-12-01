// SPDX-License-Identifier: GPL-3.0-or-later
// A PAM module for tests: accepts the users and passwords given as module
// arguments, so the real PAM library runs without real accounts.
//
//   auth    required /path/pam_urdp_test.so users=alice:secret,bob:pw
//   account required /path/pam_urdp_test.so expired=bob locked=carol
//
// expired: pam_acct_mgmt says the password must be changed; locked: the
// account is expired. "twoprompts" in auth asks for a second password (a
// one-time code), which the server cannot answer. Also in auth: "askname"
// asks for the user name (echoed), which must be the user's; "error=TEXT"
// and "info=TEXT" show a message first; "radio" asks a question of a kind
// the server does not know (PAM_RADIO_TYPE); "result=acct_expired",
// "new_authtok" or "service_err" is what it returns after a right password.
// In account: "error_for=USER" returns PAM_SERVICE_ERR.
#include <security/pam_ext.h>
#include <security/pam_modules.h>

#include <cstdlib>
#include <cstring>
#include <string>

namespace {

std::string arg(int argc, const char** argv, const char* name)
{
    const size_t n = std::strlen(name);
    for (int i = 0; i < argc; i++)
        if (std::strncmp(argv[i], name, n) == 0 && argv[i][n] == '=')
            return argv[i] + n + 1;
    return {};
}

bool flag(int argc, const char** argv, const char* name)
{
    for (int i = 0; i < argc; i++)
        if (std::strcmp(argv[i], name) == 0)
            return true;
    return false;
}

bool listed(const std::string& list, const std::string& item)
{
    return ("," + list + ",").find("," + item + ",") != std::string::npos;
}

}  // namespace

extern "C" {

PAM_EXTERN int pam_sm_authenticate(pam_handle_t* h, int, int argc, const char** argv)
{
    const char* user = nullptr;
    if (pam_get_user(h, &user, nullptr) != PAM_SUCCESS || !user)
        return PAM_USER_UNKNOWN;
    if (const std::string m = arg(argc, argv, "error"); !m.empty())
        pam_error(h, "%s", m.c_str());
    if (const std::string m = arg(argc, argv, "info"); !m.empty())
        pam_info(h, "%s", m.c_str());
    if (flag(argc, argv, "askname")) {
        char* name = nullptr;
        const int rc = pam_prompt(h, PAM_PROMPT_ECHO_ON, &name, "login: ");
        const bool same = rc == PAM_SUCCESS && name && std::strcmp(name, user) == 0;
        std::free(name);
        if (!same)
            return PAM_AUTH_ERR;
    }
    if (flag(argc, argv, "radio")) {
        char* answer = nullptr;
        const int rc = pam_prompt(h, PAM_RADIO_TYPE, &answer, "Yes or no?");
        std::free(answer);
        if (rc != PAM_SUCCESS)
            return rc;
    }
    const char* pw = nullptr;
    if (pam_get_authtok(h, PAM_AUTHTOK, &pw, nullptr) != PAM_SUCCESS || !pw)
        return PAM_AUTH_ERR;
    if (flag(argc, argv, "twoprompts")) {
        char* code = nullptr;
        const int rc = pam_prompt(h, PAM_PROMPT_ECHO_OFF, &code, "Verification code: ");
        if (rc != PAM_SUCCESS)
            return rc;
    }
    const std::string users = arg(argc, argv, "users");
    if (!listed(users, std::string(user) + ":" + pw))
        return PAM_AUTH_ERR;
    const std::string result = arg(argc, argv, "result");
    if (result == "acct_expired")
        return PAM_ACCT_EXPIRED;
    if (result == "new_authtok")
        return PAM_NEW_AUTHTOK_REQD;
    if (result == "service_err")
        return PAM_SERVICE_ERR;
    return PAM_SUCCESS;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t*, int, int, const char**) { return PAM_SUCCESS; }

PAM_EXTERN int pam_sm_acct_mgmt(pam_handle_t* h, int, int argc, const char** argv)
{
    const char* user = nullptr;
    if (pam_get_user(h, &user, nullptr) != PAM_SUCCESS || !user)
        return PAM_USER_UNKNOWN;
    if (listed(arg(argc, argv, "expired"), user))
        return PAM_NEW_AUTHTOK_REQD;
    if (listed(arg(argc, argv, "locked"), user))
        return PAM_ACCT_EXPIRED;
    if (listed(arg(argc, argv, "error_for"), user))
        return PAM_SERVICE_ERR;
    return PAM_SUCCESS;
}

}  // extern "C"
