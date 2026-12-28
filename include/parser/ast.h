/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_AST_H_
#define _KOALA_AST_H_

#include "symbol.h"

#ifdef __cplusplus
extern "C" {
#endif

#include "typespec.h"

typedef struct _SimpleFlag {
    int flag;
    Loc loc;
} SimpleFlag;

typedef struct _AnnotParam {
    char *key;
    int64_t ival;
    char *sval;
    int which;
#define ANNOT_PARAM_INT 1
#define ANNOT_PARAM_STR 2
#define ANNOT_PARAM_ID  3
} AnnotParam;

typedef struct _Annotation {
    Loc id_loc;
    char *ident;
    char *value;
    Vector *types;
    Vector *params; // Vector<AnnotParam*>
} Annotation;

typedef struct _PrefixFlags {
    SimpleFlag pub;
    SimpleFlag st;
    Annotation ann;
    /*
    second annotation:
    only the '@specialized' + '@native' combination is allowed
    */
    Annotation ann2;
    /*
    '@noesc' escape summary, routed here when combined with '@native'
    (see combine_two_annotations); empty unless present.
    */
    Annotation noesc;
} PrefixFlags;

/* identifier */
typedef struct _Ident {
    /* name */
    char *name;
    /* location */
    Loc loc;
    /* where is this ident ? */
    int where;
#define CURRENT_SCOPE  1
#define UP_SCOPE       2
#define EXT_SCOPE      3
#define BLTIN_SCOPE    4
#define PRELUDE_SCOPE  5
#define IMPORTED_SCOPE 6
    /* scope pointer */
    void *scope;
} Ident;

typedef enum _ExprKind {
    EXPR_UNK_KIND,
    EXPR_ID_KIND,
    EXPR_UNDER_KIND,
    EXPR_LITERAL_KIND,
    EXPR_SELF_KIND,
    EXPR_LIST_KIND,
    EXPR_MAP_KIND,
    EXPR_MAP_ENTRY_KIND,
    EXPR_TUPLE_KIND,
    EXPR_ANONY_KIND,
    EXPR_TYPE_KIND,
    EXPR_OPTIONAL_TYPE_KIND,
    EXPR_CALL_KIND,
    EXPR_DOT_KIND,
    EXPR_INDEX_KIND,
    EXPR_SLICE_KIND,
    EXPR_UNARY_KIND,
    EXPR_BINARY_KIND,
    EXPR_KW_KIND,
    EXPR_IS_KIND,
    EXPR_AS_KIND,
    EXPR_IN_KIND,
    EXPR_BANG_KIND,
    EXPR_CONST_PLACEHOLDER,
    EXPR_COALESCE_KIND,
    EXPR_IF_KIND,
    EXPR_MAX_KIND,
} ExprKind;

typedef enum _ExprCtx {
    EXPR_CTX_INVALID,
    /* rhs expr */
    EXPR_CTX_LOAD,
    /* lhs expr */
    EXPR_CTX_STORE,
    /* load & store */
    EXPR_CTX_LOAD_STORE,
    /* expr is called */
    EXPR_CTX_CALL,
} ExprCtx;

/* clang-format off */
#define EXPR_HEAD ExprKind kind; Loc loc; ExprCtx ctx; TypeSpec *ts; \
    TypeSpec *expected; Symbol *sym; void *arg; void *tp_args; KlrValue *ir_val;
/* clang-format on */

typedef struct _Expr {
    EXPR_HEAD
} Expr;

void expr_free(Expr *exp);
#define expr_set_loc(e, l) (e)->loc = (l)

typedef struct _LambdaExpr {
    EXPR_HEAD
    Vector *params; /* ParamDecl* */
    Expr *body;
    HashMap *scope;
} LambdaExpr;

Expr *expr_from_lambda(Vector *params, Expr *body);

typedef struct _LitExpr {
    EXPR_HEAD
    int which;
#define LIT_EXPR_INT   1
#define LIT_EXPR_FLT   2
#define LIT_EXPR_BOOL  3
#define LIT_EXPR_STR   4
#define LIT_EXPR_CHAR  5
#define LIT_EXPR_BYTES 6
#define LIT_EXPR_NONE  7
    int len;
    union {
        struct {
            int sign;
            // non-decimal literals
            int bit_mode;
            char *orginal;
            uint64_t ival;
            __int128 ival_128;
        };
        double fval;
        int bval;
        char *sval;
    };
} LitExpr;

Expr *expr_from_lit_int(char *orginal, int sign, int bit_mode, __int128 val);
Expr *expr_from_lit_float(double val);
Expr *expr_from_lit_bool(int val);
Expr *expr_from_lit_str(Buffer *buf);
Expr *expr_from_lit_char(Buffer *buf);
Expr *expr_from_lit_bytes(Buffer *buf);
Expr *expr_from_lit_none(void);
Expr *expr_from_literal(Literal *lit);
Literal *expr_to_literal(Expr *exp);

typedef struct _ConstPlaceholderExpr {
    EXPR_HEAD
    char *name;
    Literal *lit;
} ConstPlaceholderExpr;

Expr *expr_from_const_placeholder(Buffer *buf);

typedef struct _IdentExpr {
    EXPR_HEAD
    Ident id;
} IdentExpr;

#define IDENT(name, s, l) Ident name = { s, l, 0, NULL }
Expr *expr_from_ident(Ident *id);
Expr *expr_from_under(void);
Expr *expr_from_self(void);

typedef enum _IsAsResult {
    RUNTIME_CHECK = 0,
    ALWAYS_TRUE = 1,
    ALWAYS_FALSE = 2,
} IsAsResult;

typedef struct _IsExpr {
    EXPR_HEAD
    Expr *exp;
    Loc op_loc;
    TypeSpec *type;
    TypeSpec *target_ts;
    Symbol *target_sym;
    IsAsResult result;
} IsExpr;

typedef struct _AsExpr {
    EXPR_HEAD
    Expr *exp;
    Loc op_loc;
    TypeSpec *type;
    TypeSpec *target_ts;
    Symbol *target_sym;
    IsAsResult result;
} AsExpr;

typedef struct _InExpr {
    EXPR_HEAD
    Expr *lhs;
    Loc op_loc;
    Expr *rhs;
} InExpr;

Expr *expr_from_is_expr(Expr *exp, Loc op_loc, TypeSpec *type);
Expr *expr_from_as_expr(Expr *exp, Loc op_loc, TypeSpec *type);
Expr *expr_from_in_expr(Expr *lhs, Loc op_loc, Expr *rhs);

/* unary operator kind */
typedef enum _UnOpKind {
    /* + */
    UNARY_PLUS = 1,
    /* - */
    UNARY_NEG,
    /* ~ */
    UNARY_BIT_NOT,
    /* ! */
    UNARY_NOT
} UnOpKind;

typedef struct _UnaryExpr {
    EXPR_HEAD
    UnOpKind op;
    Loc op_loc;
    Expr *exp;
    // when double negation is optimized,
} UnaryExpr;

/* binary operator kind */
typedef enum _BiOpKind {
    /* +, -, *, /, %, <<, >> */
    BINARY_ADD = 1,
    BINARY_SUB,
    BINARY_MUL,
    BINARY_DIV,
    BINARY_MOD,
    BINARY_SHL,
    BINARY_SHR,

    /* &, ^, | */
    BINARY_BIT_AND,
    BINARY_BIT_XOR,
    BINARY_BIT_OR,

    /* >, >=, <, <=, ==, != */
    BINARY_GT,
    BINARY_GE,
    BINARY_LT,
    BINARY_LE,
    BINARY_EQ,
    BINARY_NEQ,

    /* &&, || */
    BINARY_AND,
    BINARY_OR,
} BiOpKind;

typedef struct _BinaryExpr {
    EXPR_HEAD
    BiOpKind op;
    Loc op_loc;
    Expr *lhs;
    Expr *rhs;
} BinaryExpr;

Expr *expr_from_unary(UnOpKind kind, Loc op_loc, Expr *e);
Expr *expr_from_binary(BiOpKind op, Loc op_loc, Expr *lhs, Expr *rhs);

typedef struct _KeyWordExpr {
    EXPR_HEAD
    Ident key;
    Expr *value;
} KeyWordExpr;

Expr *expr_from_keyword(Loc loc, Ident key, Expr *value);

typedef struct _TypeExpr {
    EXPR_HEAD
} TypeExpr;

Expr *expr_from_type(TypeSpec *type);

/* `src?` in a type argument, `src` is an expression that names a type */
typedef struct _OptionalTypeExpr {
    EXPR_HEAD
    Expr *src;
} OptionalTypeExpr;

Expr *expr_from_optional_type(Expr *src);

typedef struct _ListExpr {
    EXPR_HEAD
    Vector *vec;
} ListExpr;

Expr *expr_from_list(Vector *vec);

typedef struct _MapExpr {
    EXPR_HEAD
    Vector *vec;
} MapExpr;

Expr *expr_from_map(Vector *vec);

typedef struct _MapEntryExpr {
    EXPR_HEAD
    Expr *key;
    Expr *val;
} MapEntryExpr;

Expr *expr_from_map_entry(Expr *key, Expr *val);

typedef struct _TupleExpr {
    EXPR_HEAD
    Vector *vec;
} TupleExpr;

Expr *expr_from_tuple(Vector *vec);

typedef struct _CallExpr {
    EXPR_HEAD
    Expr *lhs;
    Vector *args;
    int done;
    /* the call is an argument or the right side of an assignment: its type parameters may be
       inferred from the parameter or variable type, which is known only after it is parsed */
    int may_wait;
    /* set when the type parameters need that type: the call is parsed again with it */
    int wait_expected;
} CallExpr;

Expr *expr_from_call(Expr *lhs, Vector *args);

typedef struct _DotExpr {
    EXPR_HEAD
    Expr *lhs;
    Ident id;
    int opt_or_bang;
#define DOT_NORMAL   0
#define DOT_OPTIONAL 1
#define DOT_BANG     2
} DotExpr;

Expr *expr_from_dot(Expr *lhs, Ident *id, int opt_or_bang);

typedef struct _IndexExpr {
    EXPR_HEAD
    Expr *lhs;
    Vector *vec;
    // index store: the type of the stored value (the value param of __setitem__)
    TypeSpec *value_ts;
} IndexExpr;

Expr *expr_from_index(Expr *lhs, Vector *vec);

typedef struct _SliceExpr {
    EXPR_HEAD
    Expr *start;
    Expr *end;
    Expr *step;
} SliceExpr;

Expr *expr_from_slice(Expr *start, Expr *stop, Expr *step);

typedef struct _RangeExpr {
    EXPR_HEAD
    Expr *start;
    Expr *stop;
    int inclusive;
} RangeExpr;

Expr *expr_from_range(Expr *start, Expr *stop, int inclusive);

typedef struct _BangExpr {
    EXPR_HEAD
    Expr *exp;
} BangExpr;

Expr *expr_from_bang(Expr *exp);

typedef struct _CoalesceExpr {
    EXPR_HEAD
    Expr *lhs;
    Expr *rhs;
} CoalesceExpr;

Expr *expr_from_coalesce(Expr *lhs, Expr *rhs);

// `if cond { then_exp } else { else_exp }` as a value (let/var initializer, '=', return,
// `= expr` function body). In an `else if` chain, else_exp is the nested IfExpr.
typedef struct _IfExpr {
    EXPR_HEAD
    Expr *cond;
    Expr *then_exp;
    Expr *else_exp;
} IfExpr;

Expr *expr_from_if(Expr *cond, Expr *then_exp, Expr *else_exp);

static inline int expr_is_literal_null(Expr *e)
{
    if (e->kind != EXPR_LITERAL_KIND) return 0;
    return ((LitExpr *)e)->which == LIT_EXPR_NONE;
}

static inline int expr_is_binary(Expr *e) { return e->kind == EXPR_BINARY_KIND; }

typedef enum _StmtKind {
    STMT_UNK_KIND,
    /* import */
    STMT_IMPORT_KIND,
    /* link */
    STMT_LINK_KIND,
    /* let/var */
    STMT_VAR_KIND,
    /* function */
    STMT_FUNC_KIND,
    /* class */
    STMT_CLASS_KIND,
    /* trait */
    STMT_TRAIT_KIND,
    /* return */
    STMT_RETURN_KIND,
    /* assignment */
    STMT_ASSIGN_KIND,
    /* break, continue */
    STMT_BREAK_KIND,
    STMT_CONTINUE_KIND,
    /* expression */
    STMT_EXPR_KIND,
    /* statements */
    STMT_BLOCK_KIND,
    /* if, while, for, switch */
    STMT_IF_KIND,
    STMT_WHILE_KIND,
    STMT_FOR_KIND,
    STMT_SWITCH_KIND,
    /* if-let */
    STMT_IF_LET_KIND,
    STMT_WHILE_LET_KIND,
    /* let (a, b) = t, var (a, b) = t */
    STMT_TUPLE_DECL_KIND,
    /* (a, b) = t */
    STMT_TUPLE_ASSIGN_KIND,
    /* enum */
    STMT_ENUM_KIND,
    /* type alias */
    STMT_TYPE_ALIAS_KIND,
    /* with r {}, with v = expr {} */
    STMT_WITH_KIND,
    STMT_MAX_KIND
} StmtKind;

/* clang-format off */
#define STMT_HEAD StmtKind kind; Loc loc; PrefixFlags flags;

/* clang-format on */

typedef struct _Stmt {
    STMT_HEAD
} Stmt;

#define stmt_set_loc(s, l) (s)->loc = (l)

#define stmt_set_prefix(s, prefix) ((Stmt *)s)->flags = (prefix)

void stmt_free(Stmt *stmt);

typedef struct _IdentAsIdent {
    Ident id;
    Ident alias_id;
} IdentAsIdent;

typedef struct _ImportStmt {
    STMT_HEAD
    char *path;
    char *alias;
    Vector *names; /* only used for 'from ... import ...' */
} ImportStmt;

Stmt *stmt_from_import(Buffer *buf, char *alias, Vector *names);

typedef struct _LinkStmt {
    STMT_HEAD
    char *path;
} LinkStmt;

Stmt *stmt_from_link(Buffer *buf);

typedef struct _VarDeclStmt {
    STMT_HEAD
    int where;
#define VAR_GLOBAL 1
#define VAR_LOCAL  2
#define VAR_FIELD  3
    int which;
#define VAR_DECL_VAR   0
#define VAR_DECL_LET   1
#define VAR_DECL_CONST 2
    int pub;
    Ident id;
    Symbol *sym;
    TypeSpec *type;
    Expr *exp;
} VarDeclStmt;

Stmt *stmt_from_var_decl(Ident id, TypeSpec *ty, int which, Expr *e);

/* let (a, b) = t, var (a, _) = t, let (a int8, b int?) = (1, nil) */
typedef struct _TupleDeclStmt {
    STMT_HEAD
    // IdentType, ts is NULL if no type is given; '_' is a placeholder
    Vector *ids;
    // VAR_DECL_VAR or VAR_DECL_LET
    int which;
    Expr *exp;
    // sym id per name, -1 for '_'
    Vector sym_ids;
    // let (a, b) = t else { ... }, NULL otherwise
    Vector *else_block;
} TupleDeclStmt;

Stmt *stmt_from_tuple_decl(Vector *ids, int which, Expr *exp);
#define var_set_where(stmt, _where) ((VarDeclStmt *)stmt)->where = _where;

typedef struct _TypeParamDecl {
    Loc loc;
    Ident id;
    int which;
#define TP_DECL_NORMAL 0
#define TP_DECL_CONST  1
#define TP_DECL_INFER  2
    union {
        Vector *bound;
        TypeSpec *const_type;
    };
    // default type argument, NULL if none (TP_DECL_NORMAL only)
    TypeSpec *dfl_ts;
} TypeParamDecl;

TypeParamDecl *type_param_new(Loc loc, Ident id, Vector *bound, TypeSpec *dfl);
TypeParamDecl *const_type_param_new(Loc loc, Ident id, TypeSpec *type);
TypeParamDecl *infer_type_param_new(Loc loc, Ident id);

typedef struct _ParamDecl {
    Loc loc;
    Ident id;
    int va_arg;
    TypeSpec *type;
    Expr *value;
} ParamDecl;

ParamDecl *param_new(Loc loc, Ident id, TypeSpec *type, Expr *value);

typedef struct _Argument {
    Loc loc;
    Ident id;
    Expr *value;
} Argument;

typedef struct _FuncDeclStmt {
    STMT_HEAD
    Ident id;
    Symbol *sym;
    Vector *tps;
    Vector *args;
    TypeSpec *ret;
    Vector *body;
    // the body is `= expr`: its value is returned, and gives the return type when none is
    // declared. A block body is plain statements, even a block of one expression.
    int is_expr_body;
    void *data;
} FuncDeclStmt;

Stmt *stmt_from_func_decl(Ident id, Vector *args, TypeSpec *ret, Vector *tps);

typedef enum _AssignOpKind {
    OP_ASSIGN = 1,
    OP_PLUS_ASSIGN,
    OP_MINUS_ASSIGN,
    OP_MULT_ASSIGN,
    OP_DIV_ASSIGN,
    OP_MOD_ASSIGN,
    OP_AND_ASSIGN,
    OP_OR_ASSIGN,
    OP_XOR_ASSIGN,
    OP_SHL_ASSIGN,
    OP_SHR_ASSIGN,
} AssignOpKind;

typedef struct _AssignStmt {
    STMT_HEAD
    AssignOpKind op;
    Loc op_loc;
    Expr *lhs;
    Expr *rhs;
    /* only used for inplace assignment, e.g. a += b -> a = a + b, bin_exp is a + b */
    Expr *bin_exp;
    // function of __iadd__, __isub__ etc.
    FuncSymbol *fn_sym;
} AssignStmt;

Stmt *stmt_from_assignment(AssignOpKind op, Expr *lhs, Expr *rhs);

/*
 * (a, b) = t, the targets are variables only and the operator is '=' only.
 * The tuple is evaluated once before any target is set.
 */
typedef struct _TupleAssignStmt {
    STMT_HEAD
    AssignOpKind op;
    Loc op_loc;
    Expr *lhs;
    Expr *rhs;
} TupleAssignStmt;

Stmt *stmt_from_tuple_assign(AssignOpKind op, Loc op_loc, Expr *lhs, Expr *rhs);

typedef struct _BlockStmt {
    STMT_HEAD
    Vector *stmts;
    int has_terminal;
} BlockStmt;

Stmt *stmt_from_block(Vector *stmts);

typedef struct _IfStmt {
    STMT_HEAD
    Expr *cond;
    Vector *block;
    Stmt *_else;
    // desugared from 'let v = expr else { ... }', block must exit
    int is_let_else;
} IfStmt;

Stmt *stmt_from_if(Expr *cond, Vector *block, Stmt *_else);

typedef struct {
    STMT_HEAD
    Symbol *sym;
    Ident id;
    Expr *cond;
    Vector *block;
    Stmt *_else;
} IfLetStmt;

Stmt *stmt_from_if_let(Ident *id, Expr *exp, Vector *block, Stmt *_else);

typedef struct _ExprStmt {
    STMT_HEAD
    Expr *exp;
} ExprStmt, RetStmt;

Stmt *stmt_from_expr(Expr *exp);

typedef struct _WhileStmt {
    STMT_HEAD
    Expr *cond;
    Vector *block;
} WhileStmt;

Stmt *stmt_from_while(Expr *cond, Vector *block);

typedef struct _WhileLetStmt {
    STMT_HEAD
    Symbol *sym;
    Ident id;
    Expr *cond;
    Vector *block;
} WhileLetStmt;

Stmt *stmt_from_while_let(Ident *id, Expr *cond, Vector *block);

/*
 * with expr { ... }: 'is_ref' is set, 'exp' is the resource, any expression of a Withable type.
 * with v = expr { ... }: 'exp' is the resource, 'id' is a new variable bound to it.
 * with let v = expr { ... } else { ... }: 'is_let' is set, 'exp' is an optional resource,
 * 'id' is bound to it when it is not nil, otherwise 'else_block' (may be NULL) runs.
 * stmt_from_with() takes a NULL 'id' for 'with r'.
 */
typedef struct _WithStmt {
    STMT_HEAD
    int is_ref;
    int is_let;
    Ident id;
    Expr *exp;
    Vector *block;
    Vector *else_block;
    /* the immutable variable of the resource in the block: 'r' or 'v' */
    Symbol *sym;
    /* resolved __enter__ and __exit__ of the resource type */
    Symbol *enter;
    Symbol *exit;
} WithStmt;

Stmt *stmt_from_with(Ident *id, Expr *exp, Vector *block);
Stmt *stmt_from_with_let(Ident *id, Expr *exp, Vector *block, Vector *else_block);

typedef struct _ForStmt {
    STMT_HEAD
    Vector *ids;
    Expr *iterable;
    Vector *block;
    Vector sym_ids;
    // element type of iterable, a tuple for multiple vars
    TypeSpec *elem_ts;
} ForStmt;

Stmt *stmt_from_for(Vector *ids, Expr *iterable, Vector *block);

/*
 * switch subject { case pat, ...: body ... }
 * A clause matches when any of its patterns matches (no fallthrough). 'case _' is the
 * default: it must be the last clause and the only pattern of its clause.
 */
typedef enum _CasePatternKind {
    CASE_PAT_VALUE, /* case expr: subject == expr */
    CASE_PAT_IN,    /* case in expr: subject in expr */
    CASE_PAT_IS,    /* case is T: subject is T */
    CASE_PAT_WILD,  /* case _ */
} CasePatternKind;

typedef struct _CasePattern {
    CasePatternKind kind;
    Loc loc;
    /* VALUE: the compared expression; IN: the container; IS/WILD: NULL */
    Expr *exp;
    /* IS: the raw type from the grammar, consumed by the semantic pass */
    TypeSpec *type;
    /* IS: resolved by the semantic pass */
    TypeSpec *target_ts;
    Symbol *target_sym;
    IsAsResult result;
    /* VALUE: set by the semantic pass when the label is a compile-time integer constant
     * (int/bool literal, enum member, or const variable). Used by the binary-search dispatch. */
    int has_const;
    int64_t const_val;
} CasePattern;

typedef struct _CaseClause {
    Loc loc;
    Vector *patterns; /* CasePattern* */
    Vector *block;    /* Stmt* */
    /* set by the semantic pass */
    int is_default;
    int is_terminal;
} CaseClause;

typedef struct _SwitchStmt {
    STMT_HEAD
    /* the subject, evaluated once */
    Expr *exp;
    /* CaseClause* */
    Vector *clauses;
    /* set by the semantic pass */
    int is_exhaustive;
    int is_terminal;
} SwitchStmt;

Stmt *stmt_from_switch(Expr *exp, Vector *clauses);
CaseClause *case_clause_new(Vector *patterns, Vector *block, Loc loc);
void case_clause_free(CaseClause *clause);
CasePattern *case_pattern_new(CasePatternKind kind, Expr *exp, TypeSpec *type, Loc loc);
void case_pattern_free(CasePattern *pat);

typedef struct _KlassStmt {
    STMT_HEAD
    Ident id;
    TypeSpec *ts;
    Symbol *sym;
    Vector *tps;
    Vector *bases;
    Vector *stmts;
} KlassDeclStmt;

typedef struct _IdentType {
    Ident id;
    TypeSpec *ts;
} IdentType;

Stmt *stmt_from_type(StmtKind kind, IdentType name, Vector *tps, Vector *bases, Vector *stmts);

#define stmt_from_klass(name, tps, bases, stmts) \
    stmt_from_type(STMT_CLASS_KIND, name, tps, bases, stmts)
#define stmt_from_trait(name, tps, bases, stmts) \
    stmt_from_type(STMT_TRAIT_KIND, name, tps, bases, stmts)

/* one member of an enum: `NAME` or `NAME = <int literal>` */
typedef struct _EnumMember {
    Ident id;
    // 0: no explicit value, the value follows the previous member
    int has_value;
    int64_t value;
    Loc value_loc;
} EnumMember;

EnumMember *enum_member_new(Ident id, int has_value, int64_t value, Loc value_loc);

typedef struct _EnumDeclStmt {
    STMT_HEAD
    Ident id;
    // Vector<EnumMember *>, in declaration order
    Vector *members;
    // desugared pub func E$name(v int64) str, registered before semantic analysis
    Stmt *name_func;
} EnumDeclStmt;

Stmt *stmt_from_enum(Ident id, Vector *members);

typedef struct _TypeAliasDeclStmt {
    STMT_HEAD
    Ident id;
    // the aliased type, may be unresolved until it is first used
    TypeSpec *ts;
} TypeAliasDeclStmt;

Stmt *stmt_from_type_alias(Ident id, TypeSpec *ts);

Stmt *stmt_from_return(Expr *exp);
Stmt *stmt_from_continue(void);
Stmt *stmt_from_break(void);

static inline bool has_specialized_meta(Stmt *stmt)
{
    Annotation *ann = &stmt->flags.ann;
    return ann->ident && !strcmp(ann->ident, "specialized");
}

static inline Vector *get_specialized_types_list(Stmt *stmt)
{
    Annotation *ann = &stmt->flags.ann;
    return ann->types;
}

/* Round `v` to the format of the float type `ts`, so a value tagged f16/bf16/f32
   holds what that format can represent, exactly as a runtime cast produces. */
double round_to_float_type(double v, TypeSpec *ts);
/* a finite value rounded to `ts` becomes infinity: the literal does not fit */
int float_round_overflows(double v, TypeSpec *ts);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_AST_H_ */
