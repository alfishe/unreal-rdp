// SPDX-License-Identifier: GPL-3.0-or-later
// PamAuthenticator against the real PAM library, with a service file in a
// directory of its own (pam_start_confdir) that uses the test module
// tests/pam/pam_urdp_test.cpp.
#include "auth/pam_auth.h"

#include <sys/stat.h>

#include <fstream>

#include "check.h"

using namespace urdp;

namespace {

const char* kDir = "test_pam_auth.d";

void write_service(const std::string& name, const std::string& auth_args, const std::string& account_args)
{
    std::ofstream f(std::string(kDir) + "/" + name);
    f << "auth required " << URDP_TEST_PAM_MODULE << " " << auth_args << "\n"
      << "account required " << URDP_TEST_PAM_MODULE << " " << account_args << "\n";
}

void test_password()
{
    PamAuthenticator pam("urdp-test", kDir);
    CHECK(pam.check("alice", "secret").result == AuthResult::Ok);
    CHECK(pam.check("alice", "wrong").result == AuthResult::BadCredentials);
    CHECK(pam.check("alice", "secre").result == AuthResult::BadCredentials);
    CHECK(pam.check("nobody", "secret").result == AuthResult::BadCredentials);
    CHECK(pam.check("bob", "pw").result == AuthResult::PasswordExpired);
    CHECK(pam.check("carol", "pw").result == AuthResult::AccountProblem);
    CHECK(pam.check("carol", "nope").result == AuthResult::BadCredentials);  // the password first
    // non-ASCII passwords pass through as UTF-8
    CHECK(pam.check("dave", "\xd0\xbf\xd0\xb0\xd1\x80\xd0\xbe\xd0\xbb\xd1\x8c").result == AuthResult::Ok);
}

void test_second_prompt()
{
    // a one-time code after the password: cannot be answered
    PamAuthenticator pam("urdp-test-otp", kDir);
    const AuthOutcome o = pam.check("alice", "secret");
    CHECK(o.result == AuthResult::BadCredentials);
}

void test_conversation()
{
    // the user name asked for: answered with the name
    CHECK(PamAuthenticator("urdp-test-name", kDir).check("alice", "secret").result == AuthResult::Ok);
    CHECK(PamAuthenticator("urdp-test-name", kDir).check("alice", "wrong").result == AuthResult::BadCredentials);
    // messages: in the detail (for the log), the login goes on
    AuthOutcome o = PamAuthenticator("urdp-test-msg", kDir).check("alice", "wrong");
    CHECK(o.result == AuthResult::BadCredentials);
    CHECK(o.detail.find("Caps_Lock_is_on") != std::string::npos && o.detail.find("Last_login_today") != std::string::npos);
    CHECK(PamAuthenticator("urdp-test-msg", kDir).check("alice", "secret").result == AuthResult::Ok);
    // a question of an unknown kind: cannot be answered
    CHECK(PamAuthenticator("urdp-test-radio", kDir).check("alice", "secret").result == AuthResult::BadCredentials);
}

void test_results()
{
    // what pam_authenticate itself may return besides yes and no
    CHECK(PamAuthenticator("urdp-test-acct", kDir).check("alice", "secret").result == AuthResult::AccountProblem);
    CHECK(PamAuthenticator("urdp-test-newtok", kDir).check("alice", "secret").result == AuthResult::PasswordExpired);
    const AuthOutcome e = PamAuthenticator("urdp-test-err", kDir).check("alice", "secret");
    CHECK(e.result == AuthResult::Error && !e.detail.empty());
    // and pam_acct_mgmt
    const AuthOutcome a = PamAuthenticator("urdp-test", kDir).check("erin", "pw");
    CHECK(a.result == AuthResult::Error && a.detail.find("account: ") == 0);
}

void test_missing_service()
{
    // no such file and no "other" in the directory: PAM refuses (libpam
    // 1.5 leaks 96 bytes in this case, LeakSanitizer reports it)
    PamAuthenticator pam("no-such-service", kDir);
    CHECK(pam.check("alice", "secret").result != AuthResult::Ok);
}

}  // namespace

int main()
{
    mkdir(kDir, 0755);
    const std::string users =
        "users=alice:secret,bob:pw,carol:pw,erin:pw,dave:\xd0\xbf\xd0\xb0\xd1\x80\xd0\xbe\xd0\xbb\xd1\x8c";
    write_service("urdp-test", users, "expired=bob locked=carol error_for=erin");
    write_service("urdp-test-name", users + " askname", "");
    write_service("urdp-test-msg", users + " error=Caps_Lock_is_on info=Last_login_today", "");
    write_service("urdp-test-radio", users + " radio", "");
    write_service("urdp-test-acct", users + " result=acct_expired", "");
    write_service("urdp-test-newtok", users + " result=new_authtok", "");
    write_service("urdp-test-err", users + " result=service_err", "");
    write_service("urdp-test-otp", users + " twoprompts", "");
    test_password();
    test_second_prompt();
    test_conversation();
    test_results();
    test_missing_service();
    CHECK(!current_user().empty());
    return test_result();
}
