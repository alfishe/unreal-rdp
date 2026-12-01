// SPDX-License-Identifier: GPL-3.0-or-later
// Who may log in: the credentials a client sent, checked by an
// Authenticator (PAM in the server, a fake in tests).
//
// Single-user mode (the server runs as the user whose desktop it shows):
// only that user may log in. A client may send the name as "user",
// "DOMAIN\user" or "user@domain"; the domain is not used. An empty name
// means the server's user.
#pragma once

#include <string>

namespace urdp {

struct Credentials
{
    std::string user;
    std::string domain;
    std::string password;
};

enum class AuthResult {
    Ok,
    NoCredentials,    // no password sent: the client expects a login screen
    BadCredentials,   // wrong password, unknown user
    NotAllowed,       // a valid user who may not log in here
    PasswordExpired,  // must be changed first
    AccountProblem,   // expired or locked account
    Error,            // the check itself failed
};

const char* auth_result_name(AuthResult r);

struct AuthOutcome
{
    AuthResult result = AuthResult::Error;
    std::string user;    // the account name that was checked
    std::string detail;  // for the log, never contains the password
};

class Authenticator
{
public:
    virtual ~Authenticator() = default;
    // user: a plain account name
    virtual AuthOutcome check(const std::string& user, const std::string& password) = 0;
};

// "DOMAIN\user" and "user@domain" -> "user"; others unchanged
std::string account_name(const std::string& user);

// The whole decision. only_user: in single-user mode the one account that
// may log in (others are refused without asking the authenticator), empty
// for any account.
AuthOutcome authenticate(const Credentials& c, Authenticator& auth, const std::string& only_user);

// Overwrites the string's characters before it is freed.
void wipe(std::string& s);

}  // namespace urdp
