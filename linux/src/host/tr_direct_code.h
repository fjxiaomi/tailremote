#pragma once

#include <stdbool.h>

/* 自定义授权码只用于手动登录，分享凭据和校验值为独立的十六进制字符串。 */
bool tr_direct_share_token_valid(const char *token);
bool tr_direct_stored_code_valid(const char *token, const char *hash);
bool tr_direct_code_valid(const char *code);
bool tr_direct_code_create(const char *code, char token[65], char hash[65]);
bool tr_direct_code_matches(const char *code, const char *token, const char *hash);
