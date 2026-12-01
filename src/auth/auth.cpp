// SPDX-License-Identifier: GPL-3.0-or-later
#include "auth/auth.h"

namespace urdp {

const char* auth_result_name(AuthResult r)
{
    switch (r) {
    case AuthResult::Ok: return "ok";
    case AuthResult::NoCredentials: return "no credentials";
    case AuthResult::BadCredentials: return "wrong user name or password";
    case AuthResult::NotAllowed: return "user not allowed";
    case AuthResult::PasswordExpired: return "password expired";
    case AuthResult::AccountProblem: return "account expired or locked";
    case AuthResult::Error: return "authentication error";
    }
    return "?";
}

std::string account_name(const std::string& user)
{
    if (const auto bs = user.rfind('\\'); bs != std::string::npos)
        return user.substr(bs + 1);
    if (const auto at = user.find('@'); at != std::string::npos)
        return user.substr(0, at);
    return user;
}

AuthOutcome authenticate(const Credentials& c, Authenticator& auth, const std::string& only_user)
{
    AuthOutcome o;
    std::string name = account_name(c.user);
    if (name.empty())
        name = only_user;
    o.user = name;
    if (c.password.empty()) {
        o.result = AuthResult::NoCredentials;
        return o;
    }
    if (name.empty()) {
        o.result = AuthResult::BadCredentials;
        o.detail = "no user name";
        return o;
    }
    if (!only_user.empty() && name != only_user) {
        o.result = AuthResult::NotAllowed;
        o.detail = "only " + only_user + " may log in (single-user mode)";
        return o;
    }
    AuthOutcome r = auth.check(name, c.password);
    r.user = name;
    return r;
}

void wipe(std::string& s)
{
    volatile char* p = s.data();
    for (size_t i = 0; i < s.size(); i++)
        p[i] = 0;
    s.clear();
}

}  // namespace urdp
