#ifndef MOD_OLLAMA_CHAT_API_H
#define MOD_OLLAMA_CHAT_API_H

#include <string>
#include <future>
#include "mod-ollama-chat_querymanager.h"

std::string QueryOllamaAPI(const std::string& prompt);

// Same call with Ollama's `format` parameter set - pass "json", or a JSON schema object
// for a backend that honours one. Returns the model's raw reply, unprocessed, so the
// caller can parse it defensively and keep the original for inspection.
std::string QueryOllamaAPIStructured(const std::string& prompt, const std::string& format);

// Checks if an API response is valid (not an error message)
bool IsValidAPIResponse(const std::string& response);

// Submits a query to the API.
std::future<std::string> SubmitQuery(const std::string& prompt);

// Declare the global QueryManager variable.
extern QueryManager g_queryManager;

#endif // MOD_OLLAMA_CHAT_API_H
