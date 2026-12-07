#pragma once

#include <Arduino.h>
#include <cJSON.h>

#define MEMORY_FILE_PATH "/setup/memory.txt"

/**
 * @brief Initialize persistent memory on the microSD card (/setup/memory.txt).
 * Creates /setup directory and /setup/memory.txt if they do not exist.
 *
 * @return true if memory file is ready for read/write, false on SD error.
 */
bool memory_tools_init();

/**
 * @brief Read the full contents of /setup/memory.txt.
 *
 * @return File contents as String (empty string if empty or unreadable).
 */
String read_memory();

/**
 * @brief Write or append text to /setup/memory.txt.
 *
 * @param content Text to store.
 * @param append If true, appends content on a new line; if false, overwrites the file.
 * @return true if write succeeded, false otherwise.
 */
bool write_memory(const String& content, bool append = false);

/**
 * @brief Attach Gemini Live functionDeclarations for read_memory and write_memory to a setup cJSON object.
 */
void memory_tools_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute a memory tool call by name and JSON arguments.
 *
 * @param name Tool name ("read_memory" or "write_memory").
 * @param args JSON object of tool arguments (may be nullptr).
 * @return Result string to send back in Gemini toolResponse.
 */
String memory_tools_execute(const char* name, cJSON* args);
