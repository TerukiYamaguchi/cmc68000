/*
 * singlestep_json.h — SingleStepTests 用の最小 JSON プルパーサ（Issue #1）
 *
 * メモリ上の JSON 文字列を先頭から読む。汎用 JSON ライブラリではなく、
 * SingleStepTests のデータが使う型（オブジェクト、配列、非負整数、エスケープの無い文字列）
 * だけを扱う。負数・小数・指数・エスケープ・true/false/null は構文エラーにする。
 * エラーは最初の1件だけ記録し、以後の呼出しはすべて失敗を返す。
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SSJ_ERROR_MAX 160

typedef struct {
    const char *p;   /* 次に読む位置 */
    const char *end; /* 入力の末尾（終端文字の位置） */
    const char *begin;
    bool failed;
    char error[SSJ_ERROR_MAX];
} ssj_parser_t;

void ssj_init(ssj_parser_t *ps, const char *text, size_t len);

/* 空白を読み飛ばし、次の文字が c なら消費して true。違えば消費せず false（エラーにしない）。 */
bool ssj_accept(ssj_parser_t *ps, char c);
/* 空白を読み飛ばし、次の文字が c であることを要求して消費する。違えばエラー。 */
bool ssj_expect(ssj_parser_t *ps, char c);

/* 文字列を buf へ読む（終端 NUL 付き）。cap に収まらなければエラー。 */
bool ssj_string(ssj_parser_t *ps, char *buf, size_t cap);
/* 32bit に収まる非負整数を読む。 */
bool ssj_u32(ssj_parser_t *ps, uint32_t *out);
/* 値を1つ読み飛ばす（対応する型のみ）。 */
bool ssj_skip_value(ssj_parser_t *ps);

/* 配列・オブジェクトの要素を順に読むための補助。
 * 最初の呼出しでは first=true を渡す。要素があれば true、閉じ括弧に達したら false を返す。
 * 2つ目以降の要素の前のカンマを消費する。エラー時は false を返し ps->failed が立つ。 */
bool ssj_next_element(ssj_parser_t *ps, char close, bool *first);

/* 入力末尾まで空白だけであることを確認する。 */
bool ssj_finish(ssj_parser_t *ps);

/* ps->failed を立ててエラー文言を記録する（最初の1件だけ）。 */
bool ssj_fail(ssj_parser_t *ps, const char *what);
