#pragma once
// SignInMessages.h — the one line shown under a sign-in field when Send Code or Validate
// fails (#1081). Every platform's wizard shows these inline, with no alert, so each has to
// fit one line and carry its own advice. They come from the status and the server's
// errorCode, never from the server's message text, which can be any length.

#include <string>

#include "EDreamClient.h"

namespace SignInMessages
{

inline std::string TooManyTries(int retryAfterSeconds)
{
    if (retryAfterSeconds > 1 && retryAfterSeconds < 120)
        return "Too many tries. Wait " + std::to_string(retryAfterSeconds) +
               " seconds, then try again.";
    return "Too many tries. Wait a minute, then try again.";
}

inline const char* ServerError() { return "Server error. Try again later."; }
inline const char* NoResponse() { return "Can't reach the server. Try again shortly."; }

inline bool IsRateLimited(int httpCode, const std::string& errorCode)
{
    return httpCode == 429 || errorCode == "RATE_LIMITED";
}

// The code was rejected (Verify code).
inline std::string ValidateFailureLine(const EDreamClient::ValidateCodeResult& r)
{
    if (r.httpCode == 0)
        return NoResponse();
    if (IsRateLimited(r.httpCode, r.errorCode))
        return TooManyTries(r.retryAfterSeconds);
    if (r.httpCode >= 500)
        return ServerError();
    if (r.errorCode == "INVALID_CODE")
        return "Wrong code. Check for typos, or start over for a new one.";
    if (r.errorCode == "CODE_EXPIRED")
        return "That code has expired. Start over for a new one.";
    if (r.errorCode == "CODE_LOCKED_OUT")
        return "Too many wrong tries for that code. Start over for a new one.";
    if (r.errorCode == "USER_NOT_FOUND")
        return "There's no account for this email. Start over with another.";
    if (r.errorCode == "UNKNOWN")  // the server's word for a passing failure
        return "Sign-in didn't go through. Try again shortly.";
    // A 4xx without a code we know, or a 200 that says it failed.
    return "Wrong or expired code. Check for typos, or start over for a new one.";
}

// The code couldn't be sent (Send code).
// The email page has its own button to create an account, so the line points to it.
inline std::string SendFailureLine(const EDreamClient::SendCodeResult& r)
{
    if (r.httpCode == 0)
        return NoResponse();
    if (IsRateLimited(r.httpCode, r.errorCode))
        return TooManyTries(r.retryAfterSeconds);
    if (r.httpCode >= 500)
        return ServerError();
    if (r.errorCode == "USER_NOT_FOUND")
        return "There's no account for this email. Check it, or create one below.";
    if (r.errorCode == "UNKNOWN")
        return "The code wasn't sent. Try again shortly.";
    return "The code wasn't sent. Check the email address and try again.";
}

}  // namespace SignInMessages
