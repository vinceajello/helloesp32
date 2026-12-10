#pragma once

#include <Arduino.h>
#include <cJSON.h>

#define NOTES_DIR_PATH "/setup/notes"

/**
 * @brief Initialize the notes storage directory on the microSD card (/setup/notes).
 * Creates /setup and /setup/notes if they do not exist.
 *
 * @return true if notes directory is ready for read/write, false on SD error.
 */
bool notes_init();

/**
 * @brief List all available note names in /setup/notes/.
 *
 * @return Newline-separated list of note names (without .txt), or "(No notes found)".
 */
String list_notes();

/**
 * @brief Read the contents of a note from /setup/notes/<name>.txt.
 *
 * @param name Note title/name (sanitized to a flat .txt filename).
 * @return Note contents, or an error/empty message if not found.
 */
String read_note(const String& name);

/**
 * @brief Write or append text to a note at /setup/notes/<name>.txt.
 *
 * @param name Note title/name (sanitized to a flat .txt filename).
 * @param content Text to store.
 * @param append If true, appends content on a new line; if false, overwrites the note.
 * @return true if write succeeded, false otherwise.
 */
bool write_note(const String& name, const String& content, bool append = false);

/**
 * @brief Delete a note file at /setup/notes/<name>.txt.
 *
 * @param name Note title/name (sanitized to a flat .txt filename).
 * @return true if the note was removed, false if not found or on error.
 */
bool remove_note(const String& name);

/**
 * @brief Attach Gemini Live functionDeclarations for read_note, list_notes, write_note, and remove_note
 *        to a setup cJSON object (reusing existing tools/functionDeclarations if present).
 */
void notes_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute a notes tool call by name and JSON arguments.
 *
 * @param name Tool name ("read_note", "list_notes", "write_note", or "remove_note").
 * @param args JSON object of tool arguments (may be nullptr).
 * @return Result string to send back in Gemini toolResponse.
 */
String notes_execute(const char* name, cJSON* args);
