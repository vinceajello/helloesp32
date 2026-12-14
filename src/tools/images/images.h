#pragma once

#include <Arduino.h>
#include <cJSON.h>

#define IMAGES_DIR_PATH "/images"

/**
 * @brief Initialize Nano Banana image generation & editing tools using GEMINI_API_KEY
 *        and GEMINI_IMAGE_MODEL from setup.txt, and ensure /images exists on SD.
 *
 * @param api_key Google Gemini API key.
 * @param image_model Image generation model name (e.g. "gemini-2.5-flash-image").
 * @return true if credentials are non-empty and /images directory is ready.
 */
bool image_tools_init(const String& api_key, const String& image_model);

/**
 * @brief Check whether Nano Banana image tools are configured.
 */
bool image_tools_is_configured();

/**
 * @brief Generate a new image from a text prompt, save it to /images/, and display it on screen.
 */
String generate_image(const String& prompt, const String& aspect_ratio = "");

/**
 * @brief Edit an existing image (defaults to the last generated/shown image) and start
 *        background conversion while Pix asks the user for the name to save it under.
 */
String edit_image(const String& instruction, const String& image_id = "");

/**
 * @brief Save the pending generated/edited image under the given name (overwriting if it
 *        already exists) and display it full-screen from its pre-converted RGB565 cache.
 */
String save_image(const String& name);

/**
 * @brief Discard any unnamed pending image and its temporary conversion/cache files.
 *        Called when a Gemini Live session ends without saving.
 */
void image_tools_discard_pending();

/**
 * @brief List all saved images in /images/.
 */
String list_images();

/**
 * @brief Load a saved image from /images/ by ID and display it full-screen on the AMOLED.
 */
String show_image(const String& image_id);

/**
 * @brief Open the gallery by displaying the first saved image in /images/.
 */
String open_gallery();

/**
 * @brief Navigate to the next saved image in /images/ (wraps around).
 */
bool show_next_image();

/**
 * @brief Navigate to the previous saved image in /images/ (wraps around).
 */
bool show_prev_image();

/**
 * @brief Hide the currently displayed image and return to Pix's face.
 */
String hide_image();

/**
 * @brief Delete a saved image from /images/ by ID.
 */
bool delete_image(const String& image_id);

/**
 * @brief Attach Gemini Live functionDeclarations for generate_image, edit_image,
 *        list_images, show_image, hide_image, and delete_image (no-op if not configured).
 */
void image_tools_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute an image tool call by name and JSON arguments.
 */
String image_tools_execute(const char* name, cJSON* args);
