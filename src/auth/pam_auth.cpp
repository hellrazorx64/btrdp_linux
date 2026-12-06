#include "auth/pam_auth.hpp"

#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <iostream>

namespace linuxrdp {

namespace {

// Minimal PAM ABI definitions so we don't require libpam0g-dev at build time.
struct pam_handle;
typedef struct pam_handle pam_handle_t;

struct pam_message {
    int msg_style;
    const char* msg;
};

struct pam_response {
    char* resp;
    int resp_retcode;
};

struct pam_conv {
    int (*conv)(int num_msg, const struct pam_message** msg,
                struct pam_response** resp, void* appdata_ptr);
    void* appdata_ptr;
};

constexpr int kPamSuccess = 0;
constexpr int kPamPromptEchoOff = 1;
constexpr int kPamPromptEchoOn = 2;
constexpr int kPamConvErr = 19;

int pam_conv_callback(
    int num_msg,
    const struct pam_message** msg,
    struct pam_response** resp,
    void* appdata_ptr) {

    if (num_msg <= 0 || !appdata_ptr) {
        return kPamConvErr;
    }
    const auto* password = static_cast<const std::string*>(appdata_ptr);
    auto* responses = static_cast<struct pam_response*>(
        std::calloc(static_cast<size_t>(num_msg), sizeof(struct pam_response)));
    if (!responses) {
        return kPamConvErr;
    }

    for (int i = 0; i < num_msg; ++i) {
        if (msg[i]->msg_style == kPamPromptEchoOff ||
            msg[i]->msg_style == kPamPromptEchoOn) {
            responses[i].resp = strdup(password->c_str());
        }
    }
    *resp = responses;
    return kPamSuccess;
}

using fn_pam_start = int (*)(const char*, const char*, const struct pam_conv*, pam_handle_t**);
using fn_pam_authenticate = int (*)(pam_handle_t*, int);
using fn_pam_acct_mgmt = int (*)(pam_handle_t*, int);
using fn_pam_end = int (*)(pam_handle_t*, int);

} // namespace

bool authenticate_pam(const std::string& username, const std::string& password) {
    if (username.empty() || password.empty()) {
        return false;
    }

    void* lib = dlopen("libpam.so.0", RTLD_LAZY);
    if (!lib) {
        std::cerr << "[auth] Failed to load libpam.so.0: " << dlerror() << "\n";
        return false;
    }

    auto pam_start_fn = reinterpret_cast<fn_pam_start>(dlsym(lib, "pam_start"));
    auto pam_auth_fn = reinterpret_cast<fn_pam_authenticate>(dlsym(lib, "pam_authenticate"));
    auto pam_acct_fn = reinterpret_cast<fn_pam_acct_mgmt>(dlsym(lib, "pam_acct_mgmt"));
    auto pam_end_fn = reinterpret_cast<fn_pam_end>(dlsym(lib, "pam_end"));

    if (!pam_start_fn || !pam_auth_fn || !pam_acct_fn || !pam_end_fn) {
        std::cerr << "[auth] Missing PAM symbols in libpam.so.0\n";
        dlclose(lib);
        return false;
    }

    std::string pwd_copy = password;
    struct pam_conv conv {
        pam_conv_callback, &pwd_copy
    };

    pam_handle_t* pamh = nullptr;
    int rc = pam_start_fn("login", username.c_str(), &conv, &pamh);
    if (rc != kPamSuccess || !pamh) {
        dlclose(lib);
        return false;
    }

    rc = pam_auth_fn(pamh, 0);
    if (rc == kPamSuccess) {
        rc = pam_acct_fn(pamh, 0);
    }

    pam_end_fn(pamh, rc);
    dlclose(lib);
    return rc == kPamSuccess;
}

} // namespace linuxrdp
