/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_PARSER_H_
#define _KOALA_PARSER_H_

#include "ast.h"
#include "ir.h"
#include "vector.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _ParserModule {
    /* module file path(xxx.klc) */
    char *path;

    /* module pkg-path(xxx) */
    char *pkg_path;

    /* per-file ParserState */
    Vector pss;

    /* module-level symbol table */
    HashMap *stbl;

    /* all imported packages */
    HashMap *imported;

    /* builtin package (std/builtin) */
    HashMap *builtin;

    /* prelude package (std/prelude) */
    HashMap *prelude;

    /* module-level IR*/
    KlrModule *m;

    /* links */
    Vector links;
} ParserModule;

typedef enum _ScopeKind {
    SCOPE_TOP,
    SCOPE_CLASS,
    SCOPE_TRAIT,
    SCOPE_FUNC,
    SCOPE_BLOCK,
    SCOPE_ANONY,
} ScopeKind;

typedef enum _BlockType {
    UNK_BLOCK,
    ONLY_BLOCK,
    IF_BLOCK,
    ELSE_BLOCK,
    IF_LET_BLOCK,
    WHILE_BLOCK,
    WHILE_LET_BLOCK,
    FOR_BLOCK,
    SWITCH_BLOCK,
    CASE_BLOCK,
    WITH_BLOCK
} BlockType;

typedef struct _ParserScope {
    /* link to scope stack */
    struct _ParserScope *next;
    /* one of ScopeKind */
    ScopeKind kind;
    /* scope name */
    char *name;
    /* scope depth */
    int depth;
    /* which block scope */
    BlockType block_type;
    /* this scope's symbol(func, class and etc.) */
    Symbol *sym;
    /* symbol table of this scope */
    HashMap *stbl;
    /* basic block */
    KlrBasicBlock *bb;
    /* continue block for loops */
    KlrBasicBlock *continue_bb;
    /* break block for loops */
    KlrBasicBlock *break_bb;
    /* resource and its __exit__ for 'with' blocks */
    KlrValue *with_res;
    Symbol *with_exit;
} ParserScope;

/* per source file */
typedef struct _ParserState {
    /* module pointer */
    ParserModule *pm;

    /* src file name */
    char *filename;

    /* statements */
    Vector stmts;

    /* klass stmts */
    Vector kls_stmts;

    /* func stmts */
    Vector fn_stmts;

    /* static func stmts */
    Vector static_methods;

    /* const global variables */
    Vector const_globals;

    /* current scope */
    ParserScope *scope;
    /* depth of scope */
    int depth;

    /* status */
    int status;
#define PS_STATUS_UNRESOLVED 0
#define PS_STATUS_RESOLVED   1
#define PS_STATUS_RESOLVING  2

    /* temperary shadows */
    Vector shadows;

    /* current file imported */
    HashMap *imported;

    /* token */
    int token;
    /*
     * Source spelling of the last non-char token, written by the lexer so a
     * syntax error can name the exact keyword (aliases like int/int64).
     */
    char tok_text[16];
    /* location of the lookahead when the last syntax error was detected;
       recorded by yyerror so error recovery and the abort fallback can point
       at the offending token instead of the skipped token range */
    Loc err_loc;
    /* the offending lookahead token itself (0 = EOF), recorded alongside
       err_loc so the abort fallback can word the message correctly */
    int err_token;
    /*
     * Spelling of the offending token, snapshotted by yyerror with err_token
     * so error recovery cannot overwrite it.
     */
    char err_text[16];
    /* multi-lines */
    int multi;
    /* errors */
    int errors;

    /* string */
    Buffer sbuf;

    /* string for print error */
    char *sval;
    /* for literal integer */
    int sign;
    /* for non-decimal literals */
    int bit_mode;

    /* tp flag */
    int tp_flag;
} ParserState;

Symbol *find_symbol(ParserState *ps, Ident *id);

/* more than MAX_ERRORS, discard remaining errors shown */
#define MAX_ERRORS 64

/* clang-format off */

#define kl_printf_error(fmt, ...) do { \
    fprintf(stdout, "%s" fmt, kl_error_prefix(), ##__VA_ARGS__); \
} while (0)

void kl_error_detail(ParserState *, Loc *);

#define kl_error(_loc, fmt, ...) do { \
    if (ps->errors++ >= MAX_ERRORS) { \
        printf("%s%s: %s%sToo many errors.\n", \
            kl_bold_seq(), ps->filename, kl_color_reset(), kl_error_prefix()); \
    } else { \
        Loc _loc_ = _loc; \
        printf("%s%s:%d:%d: %s%s" fmt "\n", \
            kl_bold_seq(), ps->filename, _loc_.line, _loc_.col, \
            kl_color_reset(), kl_error_prefix(), ##__VA_ARGS__); \
        kl_error_detail(ps, &_loc_); \
    } \
} while (0)

#define kl_warn(_loc, fmt, ...) do { \
    Loc _loc_ = _loc; \
    printf("%s%s:%d:%d: %s%s" fmt "\n", \
        kl_bold_seq(), ps->filename, _loc_.line, _loc_.col, \
        kl_color_reset(), kl_warn_prefix(), ##__VA_ARGS__); \
    kl_error_detail(ps, &_loc_); \
} while (0)

#define kl_error_incompatible_type(_loc, expected, actual) do { \
    if (ps->errors++ >= MAX_ERRORS) { \
        printf("%s%s: %s%sToo many errors.\n", \
            kl_bold_seq(), ps->filename, kl_color_reset(), kl_error_prefix()); \
    } else { \
        BUF(buf); \
        buf_write_str(&buf, kl_error_prefix()); \
        buf_write_str(&buf, "Incompatible type: expected '"); \
        type_spec_print(expected, &buf); \
        buf_write_str(&buf, "', but got '"); \
        type_spec_print(actual, &buf); \
        buf_write_str(&buf, "'.\n"); \
        Loc _loc_ = _loc; \
        printf("%s%s:%d:%d: %s%s", kl_bold_seq(), ps->filename, _loc_.line, _loc_.col, \
            kl_color_reset(), BUF_STR(buf)); \
        kl_error_detail(ps, &_loc_); \
        FINI_BUF(buf); \
    } \
} while (0)

/* clang-format on */

void parser_visit_expr(ParserState *ps, Expr *exp);
/* fold a unary '+'/'-' on a numeric literal back into the literal node */
Expr *expr_from_signed_unary(ParserState *ps, UnOpKind op, Loc op_loc, Expr *e);
/* fold a `const` initializer (whitelist constant expression) to a literal */
Literal *const_eval(ParserState *ps, Expr *exp, TypeSpec *expected);
void parse_literal_as_expected(ParserState *ps, Expr *exp, TypeSpec *expected);
/* a lambda with a parameter that has no type: it can only be resolved once the
   expected function type is known, so the enclosing construct defers it */
int lambda_needs_infer(Expr *exp);
/* lambda_needs_infer, or a list/tuple/dict literal with such a lambda nested inside */
int expr_needs_infer(Expr *exp);
void resolve_as_expected(ParserState *ps, Expr *exp, TypeSpec *expected);
/* an int value goes into an enum: report it and return 1, only an int literal converts */
int check_int_to_enum(ParserState *ps, Loc loc, TypeSpec *dst, TypeSpec *src);
void check_shift_count(ParserState *ps, TypeSpec *lhs_ts, Expr *count);
void parse_top_stmt(ParserState *ps, Stmt *stmt);

/* display_name, if not NULL, replaces path in errors and line info. */
ParserState *new_parser_state(ParserModule *pm, char *path, char *display_name);
void free_parser_state(ParserState *ps);
void kl_parse_ast_enum_name(ParserState *ps);
void kl_parse_ast_klass_meta(ParserState *ps);
void kl_parse_ast_klass_func_meta(ParserState *ps);
void kl_parse_ast_func_meta(ParserState *ps);
void kl_parse_ast_klass_field_meta(ParserState *ps);
void kl_parse_ast(ParserState *ps);
Vector *infer_func_tp(FuncSymbol *fn, Vector *args, TypeSpec *recv_ts, ParserState *ps);
Expr *call_arg_for_param(Vector *call_args, int index, const char *name);
FuncSymbol *get_current_function(ParserState *ps);
void check_mock_reference(ParserState *ps, FuncSymbol *callee, Loc loc);

int init_parser(ParserModule *module);
void fini_parser(ParserModule *module);

void parse_stmt(ParserState *ps, Stmt *stmt);

ParserScope *enter_scope(ParserState *ps, ScopeKind kind, BlockType block, char *name);
void exit_scope(ParserState *ps);
ParserScope *find_loop_scope(ParserState *ps);
void unwrap_for_if(ParserState *ps, Expr *exp, Vector *shadows);
void inherit_if_shadows(ParserState *ps, Vector *shadows);

/* switch case-pattern resolution, reusing the 'is' / 'in' operator checks */
int parser_resolve_is_pattern(ParserState *ps, Expr *subject, CasePattern *pat);
int parser_check_contains_pattern(ParserState *ps, Expr *elem, Expr *container, Loc loc);

TypeSpec *resolve_type(ParserState *ps, TypeSpec *_ts);
int check_type(ParserState *ps, TypeSpec *ts);
int type_spec_compatible(TypeSpec *dst, TypeSpec *src);

void write_to_klc(ParserModule *pm);
PkgSymbol *import_package(ParserModule *pm, char *path);
PkgSymbol *load_module(char *path, ParserModule *pm);
void kl_gen_ir(ParserModule *pm);

void init_const_placeholder(void);
void fini_const_placeholder(void);

Vector *infer_tp_from_call(FuncSymbol *fn_sym, KlassSymbol *cls_sym, CallExpr *call_exp,
                           ParserState *ps);
int infer_tp_from_generic_ref(HashMap *map, TypeSpec *param_ts, TypeSpec *arg_ts,
                              char *tp_owner_name, Loc loc, ParserState *ps);
void report_tp_conflict(ParserState *ps, Loc loc, char *name, TypeSpec *inferred, TypeSpec *got);

/* a type with no type variable at all, e.g. `list[float32]`, but not `list[T]` */
int type_is_closed(TypeSpec *ts);
/* fill omitted trailing type arguments from the parameters' defaults (see definition) */
Vector *fill_tp_defaults(Vector *tps, Vector *tp_args, ParserState *ps, Symbol *owner);
Symbol *find_or_add_func_instance(FuncSymbol *origin, Vector *tp_args, HashMap *stbl,
                                  ParserState *ps);
int tps_are_generic(Vector *tp_args);
TypeSpec *type_spec_specialize(TypeSpec *ts, Vector *tp_args, HashMap *stbl, ParserModule *pm);
Vector *find_matched_tp_args(Symbol *origin, TypeSpec *arg_ts, ParserState *ps);
int check_intf_methods(ParserModule *pm);

InstanceSymbol *find_or_add_instance(HashMap *stbl, Symbol *origin, Vector *tp_args,
                                     ParserModule *pm);

/* add Printable, Hashable and Equatable[E] to an enum, see parser.c */
void enum_add_root_bases(EnumSymbol *sym, HashMap *stbl, ParserModule *pm);

#define SPECIALIZED_NAME_PREFIX "__koala_respecialized_"

void add_specialized_func(FuncSymbol *origin, Vector *tp_args_list, ParserState *ps);
void update_specialized_func(FuncSymbol *origin, Vector *tp_args_list, ParserState *ps);
Symbol *find_ext_symbol(ParserState *ps, char *path, char *name);
Symbol *get_type_symbol(TypeSpec *ts, ParserState *ps);
Symbol *get_instance_method(InstanceSymbol *inst_sym, char *name, ParserState *ps);
Symbol *get_func_from_tp(ParserState *ps, TypeParamSymbol *tp_sym, char *name);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_PARSER_H_ */
