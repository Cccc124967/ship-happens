#pragma once

#include <string>

namespace station::login_memory {

// One form per visit to the login page. It never owns a session token.
struct Form {
    std::string server, account, password;
    bool remember_account=false, remember_password=false, auto_login=false;
    bool autofilled=false;
    bool operator==(const Form&) const = default;

    void edit_account(std::string value);
    void edit_password(std::string value);
    void clear_password();
    bool toggle_account();
    bool toggle_password();
    bool toggle_auto();
    // Only the API worker supplies the authenticated identity and token.
    bool save(const std::string& user,const std::string& token) const;
};

Form load(const std::string& server);
struct Session { std::string user,token; };
Session saved_session(const std::string& server);
bool forget_session(const std::string& server, const std::string& token);
bool forget_password(const std::string& server, const std::string& account);

} // namespace station::login_memory
