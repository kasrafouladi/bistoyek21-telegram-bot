#include <tgbot/tgbot.h>
#include <sqlite3.h>
#include <nlohmann/json.hpp>
#include <iostream>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <unordered_map>
#include <chrono>
#include <regex>
#include <thread>
#include <mutex>
//g++ -std=c++17 main.cpp -o bot -lTgBot -lboost_system -lssl -lcrypto -lsqlite3 -lpthread
using json = nlohmann::json;
using namespace TgBot;
using namespace std::chrono;

static const std::string APIKEY = "TOKEN";
static long long channelId = -1002324913514LL;
static const std::string CHANNEL_LINK = "https://t.me/bistoyek21_ric";
static const std::string MEMBERSHIP_GATE = "Welcome to the @bistoyek21_ric telegram bot!\nPlease subscribe into our channel to continue:";

static const std::string statesDBPath = "./states.db";
static const std::string chatsDBPath = "./chats.db";

Bot bot(APIKEY);

static sqlite3* statesDB = nullptr;
static sqlite3* chatsDB = nullptr;

// in-memory caches
static std::set<std::string> commandIds;
static std::set<long long> chatIds;
static std::map<std::string, std::string> userCommands; // Id -> json string

// pending admin actions
struct PendingAction {
    std::string action;   // "await_key", "await_message", "await_announce", "await_delete_key"
    std::string tempKey;  // to store command Id between steps
    std::vector<std::int32_t> messageIds;
};
static std::unordered_map<long long, PendingAction> pending; // userId -> pending
static std::mutex pendingMutex;

// ----------------- DB helpers -----------------

bool execSQL(sqlite3* db, const std::string& sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db, sql.c_str(), 0, 0, &err);
    if (rc != SQLITE_OK) {
        std::cerr << "SQL error: " << (err ? err : "") << "\n";
        if (err)
            sqlite3_free(err);
        return false;
    }
    return true;
}

void initDBs() {
    if (sqlite3_open(statesDBPath.c_str(), &statesDB) != SQLITE_OK)
        throw std::runtime_error("could not open states DB");
    if (sqlite3_open(chatsDBPath.c_str(), &chatsDB) != SQLITE_OK)
        throw std::runtime_error("could not open chats DB");
    const std::string createStates = "CREATE TABLE IF NOT EXISTS states (Id TEXT PRIMARY KEY, message_json TEXT);";
    const std::string createChats  = "CREATE TABLE IF NOT EXISTS chats (chatId INTEGER PRIMARY KEY);";
    if (!execSQL(statesDB, createStates))
        throw std::runtime_error("create states table failed");
    if (!execSQL(chatsDB, createChats))
        throw std::runtime_error("create chats table failed");
}

bool SaveState(const std::string& Id, const std::string& messageJson) {
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "INSERT OR REPLACE INTO states(Id, message_json) VALUES(?, ?);";
    if (sqlite3_prepare_v2(statesDB, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "prepare SaveState failed\n";
        return false;
    }
    sqlite3_bind_text(stmt, 1, Id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, messageJson.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        userCommands[Id] = messageJson;
        commandIds.insert(Id);
        return true;
    }
    return false;
}

bool DeleteState(const std::string& Id) {
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "DELETE FROM states WHERE Id = ?;";
    if (sqlite3_prepare_v2(statesDB, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, Id.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        userCommands.erase(Id);
        commandIds.erase(Id);
        return true;
    }
    return false;
}

void loadStates() {
    commandIds.clear();
    userCommands.clear();
    const char* sql = "SELECT Id, message_json FROM states;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(statesDB, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* Id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const char* mj = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        if (Id && mj) {
            commandIds.insert(std::string(Id));
            userCommands[std::string(Id)] = std::string(mj);
        }
    }
    sqlite3_finalize(stmt);
}

void loadChatIds() {
    chatIds.clear();
    const char* sql = "SELECT chatId FROM chats;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(chatsDB, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        long long Id = sqlite3_column_int64(stmt, 0);
        chatIds.insert(Id);
    }
    sqlite3_finalize(stmt);
}

void loadCaches() {
    loadStates();
    loadChatIds();
}

// ----------------- Verification -----------------

bool checkMembership(long long userId, long long channelIdarg) {
    try {
        std::string chatIdStr = std::to_string(channelIdarg);
        TgBot::ChatMember::Ptr member = bot.getApi().getChatMember(chatIdStr, userId);
        if (!member)
            return false;
        std::string status = member->status;
        return (status == "creator" || status == "administrator" || status == "member");
    } catch (const std::exception& e) {
        std::cerr << "checkMembership error: " << e.what() << "\n";
        return false;
    }
}

bool checkAdmin(long long userId, long long channelIdarg) {
    try {
        std::string chatIdStr = std::to_string(channelIdarg);
        TgBot::ChatMember::Ptr member = bot.getApi().getChatMember(chatIdStr, userId);
        if (!member)
            return false;
        std::string status = member->status;
        return (status == "creator" || status == "administrator");
    } catch (const std::exception& e) {
        std::cerr << "checkAdmin error: " << e.what() << "\n";
        return false;
    }
}

void AddChatIfNotExists(long long chatId) {
    if (chatIds.find(chatId) != chatIds.end())
        return;
    chatIds.insert(chatId);
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "INSERT OR IGNORE INTO chats(chatId) VALUES(?);";
    if (sqlite3_prepare_v2(chatsDB, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return;
    sqlite3_bind_int64(stmt, 1, chatId);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

bool isValIdKey(const std::string& s) {
    if (s.empty() || s.back() != '/')
        return false;
    static const std::regex re(R"(^[\x20-\x7E]+$)");
    return std::regex_match(s, re);
}

// ---------------- Serialize / Deserialize ----------------

std::string serializeMessageRefs(const boost::variant<std::int64_t, std::string> &fromChatId,
    const std::vector<std::int32_t> &messageIds, int32_t messageThreadId = 0,
    bool disableNotification = false, bool protectContent = false, bool removeCaption = false) {
    json j;
    if (fromChatId.type() == typeid(std::int64_t))
        j["from_chatId"] = boost::get<std::int64_t>(fromChatId);
    else
        j["from_chatId"] = boost::get<std::string>(fromChatId);
    j["messageIds"] = messageIds;
    j["message_threadId"] = messageThreadId;
    j["disable_notification"] = disableNotification;
    j["protect_content"] = protectContent;
    j["remove_caption"] = removeCaption;
    return j.dump();
}

bool deserializeMessageRefs(const std::string &s, boost::variant<std::int64_t, std::string> &outFromChatId,
    std::vector<std::int32_t> &outMessageIds, int32_t &outMessageThreadId, bool &outDisableNotification,
    bool &outProtectContent, bool &outRemoveCaption) {
    try {
        json j = json::parse(s);
        if (j.contains("from_chatId")) {
            if (j["from_chatId"].is_number_integer()) 
                outFromChatId = j["from_chatId"].get<std::int64_t>();
            else if (j["from_chatId"].is_string())
                outFromChatId = j["from_chatId"].get<std::string>();
            else
                return false;
        }
        else
            return false;

        if (j.contains("messageIds") && j["messageIds"].is_array()) {
            outMessageIds.clear();
            for (auto &v : j["messageIds"]) outMessageIds.push_back(v.get<std::int32_t>());
        }
        else
            return false;

        outMessageThreadId = j.value("message_threadId", 0);
        outDisableNotification = j.value("disable_notification", false);
        outProtectContent = j.value("protect_content", false);
        outRemoveCaption = j.value("remove_caption", false);
        return true;
    } catch (std::exception& e) {
        std::cerr << "deserializeMessageRefs error:" << e.what() << std::endl;
        return false;
    }
}

// ----------------- Messaging helpers -----------------

void sendSimpleMessage(long long chatId, const std::string& text) {
    try {
        bot.getApi().sendMessage(chatId, text);
    } catch (std::exception& e) {
        std::cerr << "sendSimpleMessage error: " << e.what() << "\n";
    }
}

InlineKeyboardMarkup::Ptr buildKeyboard(const std::string& command) {
    InlineKeyboardMarkup::Ptr markup(new InlineKeyboardMarkup);
    
    if(command != "main/"){
        std::vector<InlineKeyboardButton::Ptr> homeRow;
        auto homeBtn = std::make_shared<InlineKeyboardButton>();
        homeBtn->text = "Home";
        homeBtn->callbackData = "main/";
        homeRow.push_back(homeBtn);
        std::string backCommand = command;
        if (!backCommand.empty() && backCommand.back() == '/')
            backCommand.pop_back();
        while (!backCommand.empty() && backCommand.back() != '/')
            backCommand.pop_back();
        if (!backCommand.empty()) {
            auto backBtn = std::make_shared<InlineKeyboardButton>();
            backBtn->text = "Back";
            backBtn->callbackData = backCommand;
            homeRow.push_back(backBtn);
        }
        markup->inlineKeyboard.push_back(homeRow);
    }
    
    std::vector<InlineKeyboardButton::Ptr> row;
    int count = 0;
    for (const auto &Id : commandIds) {
        if (Id.size() <= command.size())
            continue;
        bool ok = true;
        for (int i = 0; ok && i < command.size(); ++i)
            if (Id[i] != command[i])
                ok = false;
        if(!ok)
            continue;
        for (int i = command.size(); ok && i + 1 < Id.size(); ++i)
            if (Id[i] == '/')
                ok = false;
        if(!ok)
            continue;
        std::string tmp = "";
        for (int i = command.size(); i + 1 < Id.size(); ++i)
            tmp += Id[i];
        auto btn = std::make_shared<InlineKeyboardButton>();
        btn->text = tmp;
        btn->callbackData = Id;
        row.push_back(btn);
        ++count;
        if (count % 3 == 0) {
            markup->inlineKeyboard.push_back(row);
            row.clear();
        }
    }
    if (!row.empty())
        markup->inlineKeyboard.push_back(row);
    return markup;
}

void sendMessageWithKeyboard(long long chatId, const std::string& text, const std::string& command) {
    try {
        auto kb = buildKeyboard(command);
        bot.getApi().sendMessage(chatId, text, nullptr, nullptr, kb);
    } catch (std::exception& e) {
        std::cerr << "sendMessageWithKeyboard error: " << e.what() << "\n";
    }
}

// sendResponse: deserialize payload, copy messages into chatId, attach keyboard to last message
bool sendResponse(long long chatId, const std::string& responseJson, const std::string& command) {
    boost::variant<std::int64_t, std::string> fromVar;
    std::vector<std::int32_t> msgIds;
    int32_t messageThreadId = 0;
    bool disableNotification = false, protectContent = false, removeCaption = false;

    bool ok = deserializeMessageRefs(responseJson, fromVar, msgIds, messageThreadId,
         disableNotification, protectContent, removeCaption);
    if (!ok)
        return false;

    boost::variant<std::int64_t, std::string> targetChat = (std::int64_t)chatId;
    std::vector<TgBot::MessageId::Ptr> newMsgIds; 
    try {
        newMsgIds = bot.getApi().copyMessages(targetChat, fromVar, msgIds, 
            messageThreadId, disableNotification, protectContent, removeCaption);
    } catch (std::exception& e) {
        std::cerr << "sendResponse[1] error for chat " << targetChat << ": " << e.what() << std::endl;
        return false;
    }

    if (newMsgIds.empty())
        return false;

    auto markup = buildKeyboard(command);
    if(markup->inlineKeyboard.empty())
        return true;
    
    int idx = newMsgIds.size() - 1;
    for (; idx >= 0; --idx)
        if (newMsgIds[idx])
            break;
    if (idx >= 0) {
        try {
            int newMessageId = newMsgIds[idx]->messageId;
            bot.getApi().editMessageReplyMarkup(targetChat, newMessageId, "", markup);
            return true;
        } catch (std::exception& e) {
            std::cerr << "sendResponse[2] error for chat " << targetChat << ": " << e.what() << std::endl;
            return false;
        }
    }
    else
        return false;
    return true;
}

void sendMembershipGate(long long chatId) {
    InlineKeyboardMarkup::Ptr m(new InlineKeyboardMarkup);
    std::vector<InlineKeyboardButton::Ptr> r1, r2;
    auto btnSub = std::make_shared<InlineKeyboardButton>();
    btnSub->text = "Subscribe"; btnSub->url = CHANNEL_LINK;
    auto btnVerify = std::make_shared<InlineKeyboardButton>();
    btnVerify->text = "Continue"; btnVerify->callbackData = "main/";
    r1.push_back(btnSub);
    r2.push_back(btnVerify);
    m->inlineKeyboard.push_back(r1);
    m->inlineKeyboard.push_back(r2);
    bot.getApi().sendMessage(chatId, MEMBERSHIP_GATE, nullptr, nullptr, m);
}

// announceToAll: call copyMessages for each user
bool announceToAll(const boost::variant<std::int64_t, std::string>& fromVar,
    const std::vector<std::int32_t>& msgIds, int32_t messageThreadId,
    bool disableNotification, bool protectContent, bool removeCaption) {
    for (auto cId: chatIds) {
        try {
            boost::variant<std::int64_t, std::string> targetChat = (std::int64_t)cId;
            auto newMsgIds = bot.getApi().copyMessages(targetChat, fromVar, msgIds, messageThreadId, disableNotification, protectContent, removeCaption);
            // optionally attach markup to last message per-user (skipped here for performance)
        } catch (std::exception& e) {
            std::cerr << "announceToAll error for chat " << cId << ": " << e.what() << std::endl;
        }
    }
    return true;
}

// ----------------- Pending action helpers -----------------

void setPending(long long userId, const std::string& action, const std::string& tempKey = "") {
    std::lock_guard<std::mutex> lk(pendingMutex);
    pending[userId] = PendingAction{action, tempKey, {}};
}

bool getPending(long long userId, PendingAction &out) {
    std::lock_guard<std::mutex> lk(pendingMutex);
    auto it = pending.find(userId);
    if (it == pending.end()) return false;
    out = it->second;
    return true;
}

void clearPending(long long userId) {
    std::lock_guard<std::mutex> lk(pendingMutex);
    pending.erase(userId);
}

// processPendingAction: uses global bot, updates pending buffer in-place
bool processPendingAction(TgBot::Message::Ptr message) {
    if (!message || !message->from || !message->chat)
        return false;
    long long userId = message->from->id;
    long long chatId = message->chat->id;
    PendingAction st;
    if (!getPending(userId, st))
        return false;
    std::string text = message->text;
    // await_announce: collect messageIds until /finalize or /cancel
    if (st.action == "await_announce") {
        if (text == "/finalize") {
            // deserialize back to proper types
            boost::variant<std::int64_t, std::string> fromVar = (std::int64_t)chatId;
            int32_t messageThreadId = 0;
            bool disableNotification=false, protectContent=false, removeCaption=false;
            if (!announceToAll(fromVar, st.messageIds, messageThreadId, disableNotification, protectContent, removeCaption))
                sendSimpleMessage(chatId, "Something went wrong while sending announcements.");
            else
                sendSimpleMessage(chatId, "Announcement sent to all users.");
            clearPending(userId);
            return true;
        } else if (text == "/cancel") {
            clearPending(userId);
            sendSimpleMessage(chatId, "Announcement canceled.");
            return true;
        }
        // push messageId into buffer and re-store pending
        st.messageIds.push_back(message->messageId);
        {
            std::lock_guard<std::mutex> lk(pendingMutex);
            pending[userId] = st;
        }
        sendSimpleMessage(chatId, "Queued for announcement. Send /finalize to broadcast or /cancel to abort.");
        return true;
    }

    // await_message: collect messageIds until /finalize or /cancel
    if (st.action == "await_message") {
        if (text == "/finalize") {
            std::string serialized = serializeMessageRefs((std::int64_t)chatId, st.messageIds);
            if (!SaveState(st.tempKey, serialized))
                sendSimpleMessage(chatId, "Error saving state.");
            else
                sendSimpleMessage(chatId, "Command saved successfully.");
            clearPending(userId);
            return true;
        } else if (text == "/cancel") {
            sendSimpleMessage(chatId, "Operation canceled.");
            clearPending(userId);
            return true;
        }
        st.messageIds.push_back(message->messageId);
        {
            std::lock_guard<std::mutex> lk(pendingMutex);
            pending[userId] = st;
        }
        sendSimpleMessage(chatId, "Message queued for command. Send /finalize to finish or /cancel to abort.");
        return true;
    }

    // await_key
    if (st.action == "await_key") {
        if (!isValIdKey(text)) {
            sendSimpleMessage(chatId, "InvalId key. Key must end with '/', only ASCII printable and no spaces.");
            clearPending(userId);
            return true;
        }
        setPending(userId, "await_message", text);
        sendSimpleMessage(chatId, "Key accepted. Now send the message(s). When finished send /finalize.");
        return true;
    }

    // await_delete_key: expect the key text as the message body
    if (st.action == "await_delete_key") {
        if (!DeleteState(text))
            sendSimpleMessage(chatId, "Error deleting state or it dId not exist.");
        else {
            userCommands.erase(text);
            commandIds.erase(text);
            sendSimpleMessage(chatId, "Command deleted successfully.");
        }
        clearPending(userId);
        return true;
    }

    clearPending(userId);
    return true;
}

// ----------------- Admin command handler -----------------

bool handleAdminCommands(TgBot::Message::Ptr message, const std::string& text) {
    if (!message || !message->from || !message->chat)
        return false;
    long long userId = message->from->id;
    long long chatId = message->chat->id;
    if (!checkAdmin(userId, channelId))
        return false;

    if (text == "states/") {
        std::string msgText = "Available states:\n";
        for (const auto& Id : commandIds)
            msgText += Id + "\n";
        sendSimpleMessage(chatId, msgText);
        return true;
    }
    if (text == "save-command/") {
        sendSimpleMessage(chatId, "Please enter the key for the new command (must end with '/', only ASCII printable and no spaces).");
        setPending(userId, "await_key");
        return true;
    }
    if (text == "delete-command/") {
        sendSimpleMessage(chatId, "Please enter the key of the command to delete.");
        setPending(userId, "await_delete_key");
        return true;
    }
    if (text == "announce/") {
        sendSimpleMessage(chatId, "Please send messages to include in the announcement. When finished send /finalize.");
        setPending(userId, "await_announce");
        return true;
    }
    return false;
}

// ----------------- Main -----------------

int main() {
    try {
        initDBs();
        loadCaches();

        bot.getEvents().onCallbackQuery([&](TgBot::CallbackQuery::Ptr query) {
            try {
                if (!query)
                    return;
                if (query->message) {
                    std::string text = query->data;
                    long long chatId = query->message->chat->id;
                    if(text.empty())
                        return;
                    bot.getApi().answerCallbackQuery(query->id, "Done", false);
                    std::string responseJson;
                    auto it = userCommands.find(text);
                    if (it == userCommands.end()) {
                        text = "main/";
                        auto it2 = userCommands.find(text);
                        if (it2 == userCommands.end()) {
                            sendSimpleMessage(chatId, "Blank");
                            return;
                        }
                        else
                            responseJson = it2->second;
                        }
                    else
                        responseJson = it->second;
                    if (!sendResponse(chatId, responseJson, text))
                        sendSimpleMessage(chatId, "No content available.");
                }

            } catch (std::exception &e) {
                    std::cerr << "callback handler error: " << e.what() << std::endl;
            }
        });

        bot.getEvents().onAnyMessage([&](TgBot::Message::Ptr message) {
            long long userId = message->from->id;
            long long chatId = message->chat->id;
            std::string text = message->text;

            if (userId)
                AddChatIfNotExists(chatId);

            if (!checkMembership(userId, channelId)) {
                sendMembershipGate(chatId);
                return;
            }
            // pending actions first
            if (processPendingAction(message))
                return;
            // admin commands
            if (handleAdminCommands(message, text))
                return;
            // normal command flow: lookup userCommands by exact text
            std::string responseJson;
            auto it = userCommands.find(text);
            if (it == userCommands.end()) {
                text = "main/";
                auto it2 = userCommands.find(text);
                if (it2 == userCommands.end()) {
                    sendSimpleMessage(chatId, "Blank");
                    return;
                }
                else
                    responseJson = it2->second;
            }
            else
                responseJson = it->second;

            if (!sendResponse(chatId, responseJson, text))
                sendSimpleMessage(chatId, "No content available.");
        });

        std::cout << "Bot started. Press Ctrl+C to stop." << std::endl;
        TgBot::TgLongPoll longPoll(bot);
        while (true) {
            longPoll.start();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    } catch (std::exception& e) {
        std::cerr << "Fatal: " << e.what() << std::endl;
        return -1;
    }
    return 0;
}
