#pragma once

#include <Arduino.h>
#include <cJSON.h>

/**
 * @brief Initialize Google Calendar tools using OAuth 2.0 credentials.
 *
 * @param client_id Google OAuth 2.0 Client ID.
 * @param client_secret Google OAuth 2.0 Client Secret.
 * @param refresh_token Google OAuth 2.0 Refresh Token (with calendar scope).
 * @param calendar_id Target calendar ID (empty defaults to "primary").
 * @param timezone Default IANA timezone (e.g. "Europe/Rome"; empty defaults to "UTC").
 * @return true if client_id, client_secret, and refresh_token are non-empty.
 */
bool calendar_tools_init(const String& client_id,
                         const String& client_secret,
                         const String& refresh_token,
                         const String& calendar_id = "",
                         const String& timezone = "");

/**
 * @brief Check whether Google Calendar credentials are configured.
 */
bool calendar_tools_is_configured();

/**
 * @brief List events from Google Calendar within an optional time range.
 *
 * @param time_min Lower bound (RFC3339, e.g. "2026-12-11T00:00:00Z"). Empty defaults to now (if synced).
 * @param time_max Upper bound (RFC3339). Optional.
 * @param max_results Maximum number of events to return (1..50, default 10).
 * @param query Free-text search query. Optional.
 * @param calendar_id Calendar ID (empty uses configured default / "primary").
 * @return Human-readable list of events (ID, summary, start, end, location) or error message.
 */
String list_events(const String& time_min = "",
                   const String& time_max = "",
                   int max_results = 10,
                   const String& query = "",
                   const String& calendar_id = "");

/**
 * @brief Create a new event on Google Calendar.
 *
 * @param summary Event title.
 * @param start_time Start time in RFC3339 (e.g. "2026-12-11T14:00:00+01:00") or "YYYY-MM-DD" for all-day.
 * @param end_time End time in RFC3339 or "YYYY-MM-DD" for all-day.
 * @param description Optional event description.
 * @param location Optional event location.
 * @param timezone Optional IANA timezone (defaults to configured TIMEZONE or "UTC").
 * @param calendar_id Calendar ID (empty uses configured default / "primary").
 * @return Confirmation with event ID and details, or error message.
 */
String create_event(const String& summary,
                    const String& start_time,
                    const String& end_time,
                    const String& description = "",
                    const String& location = "",
                    const String& timezone = "",
                    const String& calendar_id = "");

/**
 * @brief Update an existing event on Google Calendar (PATCH).
 *        Only non-empty fields are modified.
 *
 * @param event_id Google Calendar event ID.
 * @param summary New title (optional).
 * @param start_time New start time (RFC3339 or "YYYY-MM-DD", optional).
 * @param end_time New end time (RFC3339 or "YYYY-MM-DD", optional).
 * @param description New description (optional).
 * @param location New location (optional).
 * @param timezone Optional IANA timezone for start/end.
 * @param calendar_id Calendar ID (empty uses configured default / "primary").
 * @return Confirmation with updated event details, or error message.
 */
String update_event(const String& event_id,
                    const String& summary = "",
                    const String& start_time = "",
                    const String& end_time = "",
                    const String& description = "",
                    const String& location = "",
                    const String& timezone = "",
                    const String& calendar_id = "");

/**
 * @brief Query free/busy intervals for a calendar over a time range.
 *
 * @param time_min Start of interval (RFC3339 with offset or 'Z').
 * @param time_max End of interval (RFC3339 with offset or 'Z').
 * @param timezone Optional IANA timezone (defaults to configured TIMEZONE or "UTC").
 * @param calendar_id Calendar ID (empty uses configured default / "primary").
 * @return Summary of busy blocks or "Free", or error message.
 */
String freebusy_query(const String& time_min,
                      const String& time_max,
                      const String& timezone = "",
                      const String& calendar_id = "");

/**
 * @brief Attach Gemini Live functionDeclarations for list_events, create_event,
 *        update_event, and freebusy_query to a setup cJSON object (no-op if not configured).
 */
void calendar_tools_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute a calendar tool call by name and JSON arguments.
 *
 * @param name Tool name ("list_events", "create_event", "update_event", or "freebusy_query").
 * @param args JSON object of tool arguments (may be nullptr).
 * @return Result string to send back in Gemini toolResponse.
 */
String calendar_tools_execute(const char* name, cJSON* args);
