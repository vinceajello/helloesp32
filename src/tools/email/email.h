#pragma once

#include <Arduino.h>
#include <cJSON.h>

/**
 * @brief Initialize Gmail IMAP tools using an email address and Google App Password.
 *
 * @param email Gmail address (e.g. "user@gmail.com").
 * @param app_password 16-character Google App Password.
 * @return true if both credentials are non-empty and tools are enabled.
 */
bool email_tools_init(const String& email, const String& app_password);

/**
 * @brief Check whether Gmail credentials are configured.
 */
bool email_tools_is_configured();

/**
 * @brief Fetch the latest 10 unread emails (UID, From, Date, Subject) from INBOX
 *        without marking them as read.
 */
String read_latest_emails();

/**
 * @brief Fetch headers and plain-text body of a specific email by UID (without marking read)
 *        so the assistant can read or summarize it.
 */
String read_email(const String& uid);

/**
 * @brief Mark a specific email UID as read (\Seen) in INBOX.
 */
bool mark_email_as_read(const String& uid);

/**
 * @brief Attach Gemini Live functionDeclarations for read_latest_emails, read_email,
 *        and mark_email_as_read to a setup cJSON object (no-op if not configured).
 */
void email_tools_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute an email tool call by name and JSON arguments.
 *
 * @param name Tool name ("read_latest_emails", "read_email", or "mark_email_as_read").
 * @param args JSON object of tool arguments (may be nullptr).
 * @return Result string to send back in Gemini toolResponse.
 */
String email_tools_execute(const char* name, cJSON* args);
