// SPDX-License-Identifier: GPL-3.0-or-later
#include "auth/pam_auth.h"

#include <pwd.h>
#include <security/pam_appl.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <vector>

namespace urdp {

namespace {

struct Conversation
{
    const std::string* user;
    const std::string* password;
    int password_prompts = 0;
    std::string messages;  // what PAM told the user, for the log
};

char* dup(const std::string& s)
{
    char* p = static_cast<char*>(std::malloc(s.size() + 1));
    if (p)
        std::memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

// Answers the password prompt with the password and the name prompt with
// the name. A second password prompt (a one-time code, a new password) has
// no answer: the login fails.
int converse(int n, const pam_message** msg, pam_response** resp, void* data)
{
    auto* c = static_cast<Conversation*>(data);
    auto* r = static_cast<pam_response*>(std::calloc(static_cast<size_t>(n), sizeof(pam_response)));
    if (!r)
        return PAM_BUF_ERR;
    for (int i = 0; i < n; i++) {
        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_OFF:
            if (++c->password_prompts > 1)
                goto fail;
            r[i].resp = dup(*c->password);
            break;
        case PAM_PROMPT_ECHO_ON:
            r[i].resp = dup(*c->user);
            break;
        case PAM_ERROR_MSG:
        case PAM_TEXT_INFO:
            if (msg[i]->msg) {
                if (!c->messages.empty())
                    c->messages += "; ";
                c->messages += msg[i]->msg;
            }
            break;
        default:
            goto fail;
        }
    }
    *resp = r;
    return PAM_SUCCESS;
fail:
    for (int i = 0; i < n; i++) {
        if (r[i].resp) {
            std::memset(r[i].resp, 0, std::strlen(r[i].resp));
            std::free(r[i].resp);
        }
    }
    std::free(r);
    return PAM_CONV_ERR;
}

}  // namespace

AuthOutcome PamAuthenticator::check(const std::string& user, const std::string& password)
{
    AuthOutcome o;
    o.user = user;
    Conversation c{&user, &password, 0, {}};
    const pam_conv conv{converse, &c};
    pam_handle_t* h = nullptr;
    int rc = confdir_.empty() ? pam_start(service_.c_str(), user.c_str(), &conv, &h)
                              : pam_start_confdir(service_.c_str(), user.c_str(), &conv, confdir_.c_str(), &h);
    if (rc != PAM_SUCCESS) {
        o.result = AuthResult::Error;
        o.detail = "pam_start: " + std::string(pam_strerror(h, rc));
        if (h)
            pam_end(h, rc);
        return o;
    }
    rc = pam_authenticate(h, PAM_DISALLOW_NULL_AUTHTOK);
    if (rc == PAM_SUCCESS) {
        rc = pam_acct_mgmt(h, PAM_DISALLOW_NULL_AUTHTOK);
        switch (rc) {
        case PAM_SUCCESS: o.result = AuthResult::Ok; break;
        case PAM_NEW_AUTHTOK_REQD: o.result = AuthResult::PasswordExpired; break;
        case PAM_ACCT_EXPIRED:
        case PAM_PERM_DENIED:
        case PAM_AUTH_ERR: o.result = AuthResult::AccountProblem; break;
        default: o.result = AuthResult::Error; break;
        }
        if (rc != PAM_SUCCESS)
            o.detail = std::string("account: ") + pam_strerror(h, rc);
    } else {
        switch (rc) {
        case PAM_AUTH_ERR:
        case PAM_USER_UNKNOWN:
        case PAM_CRED_INSUFFICIENT:
        case PAM_CONV_ERR:  // asked for more than a password
        case PAM_MAXTRIES: o.result = AuthResult::BadCredentials; break;
        case PAM_ACCT_EXPIRED: o.result = AuthResult::AccountProblem; break;
        case PAM_NEW_AUTHTOK_REQD: o.result = AuthResult::PasswordExpired; break;
        default: o.result = AuthResult::Error; break;
        }
        o.detail = pam_strerror(h, rc);
    }
    if (!c.messages.empty())
        o.detail += (o.detail.empty() ? "" : " (") + c.messages + (o.detail.empty() ? "" : ")");
    pam_end(h, rc);
    return o;
}

std::string current_user()
{
    std::vector<char> buf(16384);
    passwd pw{};
    passwd* res = nullptr;
    if (getpwuid_r(geteuid(), &pw, buf.data(), buf.size(), &res) != 0 || !res)
        return {};
    return res->pw_name;
}

}  // namespace urdp
