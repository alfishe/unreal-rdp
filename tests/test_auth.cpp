// SPDX-License-Identifier: GPL-3.0-or-later
#include "auth/auth.h"

#include <vector>

#include "check.h"

using namespace urdp;

namespace {

struct Fake : Authenticator
{
    std::vector<std::string> asked;
    AuthOutcome check(const std::string& user, const std::string& password) override
    {
        asked.push_back(user);
        AuthOutcome o;
        o.result = user == "alice" && password == "pw" ? AuthResult::Ok : AuthResult::BadCredentials;
        return o;
    }
};

void test_account_name()
{
    CHECK(account_name("alice") == "alice");
    CHECK(account_name("HOST\\alice") == "alice");
    CHECK(account_name(".\\alice") == "alice");
    CHECK(account_name("alice@example") == "alice");
    CHECK(account_name("") == "");
    CHECK(account_name("A\\B\\alice") == "alice");
}

void test_single_user()
{
    Fake f;
    CHECK(authenticate({"alice", "", "pw"}, f, "alice").result == AuthResult::Ok);
    CHECK(authenticate({"WS\\alice", "", "pw"}, f, "alice").result == AuthResult::Ok);
    CHECK(authenticate({"alice", "WORKGROUP", "pw"}, f, "alice").result == AuthResult::Ok);  // domain unused
    CHECK(authenticate({"", "", "pw"}, f, "alice").result == AuthResult::Ok);  // no name: the server's user
    CHECK(authenticate({"alice", "", "bad"}, f, "alice").result == AuthResult::BadCredentials);
    const size_t before = f.asked.size();
    const AuthOutcome o = authenticate({"bob", "", "pw"}, f, "alice");
    CHECK(o.result == AuthResult::NotAllowed && o.user == "bob");
    CHECK(f.asked.size() == before);  // another user: PAM is not even asked
    CHECK(authenticate({"alice", "", ""}, f, "alice").result == AuthResult::NoCredentials);
    CHECK(f.asked.size() == before);
}

void test_any_user()
{
    Fake f;
    CHECK(authenticate({"alice", "", "pw"}, f, "").result == AuthResult::Ok);
    CHECK(authenticate({"bob", "", "pw"}, f, "").result == AuthResult::BadCredentials);
    CHECK(authenticate({"", "", "pw"}, f, "").result == AuthResult::BadCredentials);
    CHECK(f.asked.size() == 2);
}

void test_wipe()
{
    std::string s = "secret";
    const char* p = s.data();
    wipe(s);
    CHECK(s.empty());
    CHECK(p[0] == 0);
}

}  // namespace

int main()
{
    test_account_name();
    test_single_user();
    test_any_user();
    test_wipe();
    for (auto r : {AuthResult::Ok, AuthResult::NoCredentials, AuthResult::BadCredentials, AuthResult::NotAllowed,
                   AuthResult::PasswordExpired, AuthResult::AccountProblem, AuthResult::Error})
        CHECK(auth_result_name(r)[0] != '?');
    return test_result();
}
