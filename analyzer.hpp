#pragma once
#include <map>
#include <set>
#include <string>
#include <vector>

#include "parser.hpp"

// ハードウェア制約: カーネル用の範囲(0番地から始まり，カーネルモードのプログラムが変数とスタックを置くメインメモリの範囲)の大きさ(バイト)
// (ROM用ではグローバル変数とスタックがこの範囲に収まる必要がある)
const int KERNEL_MEMORY_SIZE = 32768;
// Qosmosの取り決め: プロセスに割り振れる最も大きい領域の大きさ(バイト)
const int EXEC_REGION_MAX_SIZE = 98304;
// Qosmosの取り決め: 領域の末尾のうち，コマンド名と引数を置くために取る大きさ(バイト)
// (スタックはここに置いたコマンド名と引数の下から伸びる)
const int EXEC_ARGS_AREA_SIZE = 256;
// 最も大きい領域のうち，命令列・グローバル変数・スタックを置ける範囲の大きさ(バイト)．以下，この範囲を実行ファイル用の範囲と呼ぶ
const int EXEC_AREA_SIZE = EXEC_REGION_MAX_SIZE - EXEC_ARGS_AREA_SIZE;
// Qosmosの取り決め: 実行ファイルがスタックの量を未定としている場合に，そのプロセスへ割り振るスタックの量(バイト)
// (スタックの量を見積もれないプログラムが実行ファイル用の範囲に収まるかも，この量で検査する)
const int EXEC_DEFAULT_STACK_SIZE = 4096;
// Qosmosの取り決め: プロセスの終了をQosmosへ伝えるシステムコールの番号
// (Qosmosの実行ファイル向けライブラリが定義する終了の機能の番号と揃える)
const int SYSCALL_EXIT_NUMBER = 5;
// Qosmosの取り決め: システムコールの命令を実行する時点で，SPから順に置く値の並びのバイト数
// (戻り値の置き場・番号・引数を4バイトずつ置く)
const int SYSCALL_ARGS_BYTES = (2 + SYSCALL_ARG_COUNT) * 4;
// ハードウェア制約: ROM用のプログラムの最大命令数
// (ROM自体に固定容量は無く，ROM_SIZEはコンパイル対象プログラムのサイズに応じてアセンブラが自動算出する．
//  ハードウェアがROMへ渡すプログラムカウンタの下位ビットの幅(14ビット)がちょうど表現できる命令数であり，アセンブラの上限とも揃える．
//  pn2asm.cppで生成後に検査する．上限を増やす場合は，ハードウェアがROMへ渡すプログラムカウンタの下位ビットの幅とアセンブラの上限も合わせて変える)
const int MAX_INSTRUCTION_COUNT = 16384;
// ハードウェア制約: 1命令がメモリ上に占めるバイト数 (実行ファイル用の命令列の大きさを求めるのに使う)
const int INSTRUCTION_BYTES = 8;
// ハードウェア制約: 汎用レジスタの本数 (r0〜r15の16本)
const int MAX_REG = 16;

// 整数昇格後の型が符号付き(int)かどうかを返す
// (char/shortは符号の有無によらずintへ昇格するため，符号付きでないのはunsigned intのスカラーと，
//  番地を符号なしの値として比較するポインタ・nullptrのみ)
bool is_promoted_signed(const type_t &type);
// 値がポインタ(関数ポインタ・nullptrを含む)として扱われるかどうかを返す
// (条件式でnullptrを偽とする判定や，整数との取り違えの検査に使う)
bool is_pointer_like(const type_t &type);
// 二項演算を符号付きで行うかどうかを返す
// (シフトは左オペランドの型だけで決まり，それ以外は両方のオペランドが昇格後intなら符号付き)
bool is_signed_operation(const std::string &op, const type_t &lhs, const type_t &rhs);

// エラーメッセージに表示する，ソースに書かれた形の名前を返す
// (staticを付けた宣言の名前は意味解析が「元の名前.ファイルの番号」へ置き換えるため，数字だけの部分を取り除く)
std::string source_name(const std::string &name);

// 定数式の値
struct const_value_t {
    long long value;    // 値 (符号付きなら-2147483648〜2147483647，符号なしなら0〜4294967295の範囲に折り返し済み)
    bool is_signed;     // 昇格後の型が符号付き(int)か (falseならunsigned int)
};

// 変数の置き場所の種別
typedef enum {
    LOC_REGISTER,   // レジスタ直結 (LED等のハードウェア変数)
    LOC_GLOBAL,     // メモリ上の絶対番地 (グローバル変数)
    LOC_LOCAL,      // スタックフレームのローカル変数領域 (addressはその領域の先頭からのバイトオフセット)
    LOC_PARAM,      // スタックフレームの引数領域 (addressはその領域の先頭からのバイトオフセット)
    LOC_CONST,      // 置き場所を持たないコンパイル時定数 (const変数．参照箇所へ値を直接埋め込む)
} location_t;

// シンボル情報
struct symbol_t {
    std::string name;       // 変数名
    type_t type;            // 型情報
    location_t location;    // 置き場所の種別
    int address;            // レジスタ番地 / メモリ絶対番地 / フレーム内オフセット / 定数値の32ビットのビット列 (locationに応じて解釈)
    bool readable;          // 読み込み可能かどうか (falseの参照はコンパイルエラー)
    bool writable;          // 書き込み可能かどうか (falseへの代入はコンパイルエラー)
};

// 構造体メンバ1つ分の情報 (構造体先頭からのオフセットまで確定させた状態で保持する)
struct struct_member_t {
    std::string name;    // メンバ名
    type_t type;         // メンバの型 (スカラーまたは固定長配列．ネスト構造体は非対応)
    int offset_words;    // 構造体先頭からのオフセット(ワード単位)
};

// 構造体定義1つ分の情報 (構造体名→この情報がstruct_defs_に登録される)
struct struct_def_t {
    std::vector<struct_member_t> members;  // 宣言順のメンバ一覧
    int total_words;                       // 構造体全体が占めるワード数
};

// 型の論理バイト数を返す (配列は要素数×要素のバイト数．構造体はstruct_defsのメンバ構成から求める)
int type_size_bytes(const type_t &type, const std::map<std::string, struct_def_t> &struct_defs);

// 意味解析の結果 (コード生成が参照する情報をまとめたもの．各表はアナライザが保持する実体を指す)
struct analysis_result_t {
    // 関数名→引数のシンボル列 (コード生成で引数の書き込み先の位置に使う)
    const std::map<std::string, std::vector<const symbol_t *>> &func_params;
    // 構造体名→メンバ構成 (コード生成が，構造体の要素1個分が占めるバイト数とメンバのオフセットを求めるのに使う．
    //  構造体配列は，このバイト数×添字ぶんだけ先頭からずらして各要素の位置を求める)
    const std::map<std::string, struct_def_t> &struct_defs;
    // 関数名→ローカル変数領域のバイト数 (コード生成がスタックフレームの大きさを決めるのに使う)
    const std::map<std::string, int> &func_local_sizes;
    // 関数名→呼び出しうる関数名の集合 (コード生成が最大スタック使用量を求めるのに使う．
    //  関数ポインタを通した呼び出しは呼び出し先が実行時に決まるため，番地を取得された関数のうち型が一致するものを呼びうるものとして含める)
    const std::map<std::string, std::set<std::string>> &call_graph;
    int global_size;   // グローバル変数・文字列リテラルが占めるバイト数
    bool is_bin_mode;  // Qosmosの実行ファイル用に解析したか (falseならROM用)
};

// ASTを受け取り，意味検査とシンボルテーブル構築を行うアナライザ
class Analyzer {
public:
    Analyzer(node_t *root, const include_graph_t &include_graph, bool is_bin_mode, int global_base);
    std::map<std::string, const symbol_t *> operator()();   // 意味解析を実行してシンボルテーブルを返す
    analysis_result_t result() const;   // コード生成が参照する解析結果を返す

private:
    node_t *root_;                                       // AST
    const include_graph_t include_graph_;                // ファイルごとの取り込み先
    const bool is_bin_mode_;                             // Qosmosの実行ファイル用に解析するか (falseならROM用)
    const int global_base_;                              // グローバル変数・文字列リテラルを置き始める番地 (ここから上へ順に割り当てる)

    // 解析の成果物 (result()でコード生成へ渡す)
    std::map<std::string, const symbol_t *> symbols_;    // シンボルテーブル (変数名→保存先番地等の対応表)
    std::map<std::string, std::vector<const symbol_t *>> func_params_;  // 関数名→引数のシンボル列
    std::map<std::string, struct_def_t> struct_defs_;    // 構造体名→メンバ構成の対応表
    std::map<std::string, int> func_local_sizes_;        // 関数名→ローカル変数領域のバイト数
    std::map<std::string, std::set<std::string>> call_graph_;  // 関数名→呼び出しうる関数名の集合
    int global_size_;                                    // 割り当て済みのグローバル変数・文字列リテラルのバイト数

    // 解析の途中で使う情報
    std::map<std::string, std::map<std::string, std::string>> numbered_names_;  // ファイル名→(そのファイルのstaticの宣言の名前→番号付きの名前)
    std::map<std::string, std::vector<const node_t *>> static_decls_;           // staticの宣言の名前→その名前のstaticの宣言 (ファイルごとに1つ)
    std::map<std::string, type_t> func_names_;           // 定義済み関数名→戻り値型の対応表
    std::map<std::string, std::shared_ptr<func_sig_t>> func_sigs_;  // 関数名→シグネチャ (関数の番地の型と呼び出しの引数検査に使う)
    std::set<std::string> addr_taken_funcs_;             // 番地を取得された関数名 (関数ポインタを通して呼ばれうる関数)
    std::map<std::string, std::vector<type_t>> indirect_call_types_;  // 関数ポインタを通した呼び出しを含む関数(呼び出し元)の名前→呼び出した関数ポインタの型の並び
    std::map<std::string, node_t *> global_var_decls_;   // グローバル変数名(const変数を含む)→宣言ノード (宣言順によらず型・値を解決する)
    std::map<std::string, node_t *> struct_decl_nodes_;  // 構造体名→構造体定義ノード (宣言順によらずメンバ構成を解決する)
    std::set<std::string> enum_names_;                   // 定義済みの列挙型名
    std::set<const node_t *> resolving_decls_;           // 型・値を解決中の宣言ノード (循環参照の検出用)
    int local_size_;                                     // 現在解析中の関数のローカル変数領域に確保済みのバイト数
    std::vector<std::map<std::string, const symbol_t *>> scopes_;  // ローカル変数のスコープスタック (内側ほど後ろ)
    int loop_depth_ = 0;                                 // ループの入れ子の深さ (break/continueの検査用)
    int switch_depth_ = 0;                               // switchの入れ子の深さ (breakの検査用)
    std::string current_function_;                       // 現在解析中の関数名 (呼び出しグラフ構築用)
    type_t current_return_type_;                         // 現在解析中の関数の戻り値型 (return文の整合性検査用)

    // 解析メソッド
    void collect_static_names();                            // 1パス目: staticを付けた宣言の名前を集め，ファイルごとに一意な名前を決める
    void index_global_decls();                              // 2パス目: staticの名前の置き換え，グローバル宣言の索引作成と名前の重複検査
    bool is_value_name_declared(const std::string &name) const;  // 変数(const変数・列挙子を含む)・関数・ハードウェア変数に，その名前のものが宣言済みかを返す
    // ローカル変数・引数の名前が，構造体名・列挙型名・列挙子と同じならエラーにする (typedef名と同じ名前は構文解析がエラーにする)
    void check_not_struct_enum_name(const node_t *decl) const;
    void check_static_in_includer(const node_t *decl) const;  // staticでない宣言と同じ名前のstaticが，その宣言のファイルを取り込んだファイルにあればエラーにする
    // 3パス目: 部分木の中で，構文解析が型を持たせたノード(宣言・キャスト・sizeof)の型に現れる列挙型名が定義済みであることを確かめる
    // (列挙型はintと同じに扱い，以降の検査で型を区別しないため，型を参照する経路によらずここでまとめて確かめる)
    void check_enum_names(const node_t *node) const;
    void check_enum_name(const type_t &type, const loc_t &loc) const;  // 型(関数ポインタの戻り値型・引数型を含む)に現れる列挙型名が定義済みであることを確かめる
    void collect_globals();                                 // 4パス目: const変数・構造体定義・グローバル変数の登録と関数名の収集
    // 定数式をコンパイル時に計算する (初期化子・配列サイズ・case値・asm文の入力)
    // 実行時の演算と同じく，整数昇格と符号の規則に従い32ビットで折り返した値を返す
    // sizeof(変数名)の解決にシンボルテーブル参照が必要なため非static
    // is_annotatedには，式の型注釈を終えているかを渡す (終えていれば整数リテラルの符号を注釈した型から決める)
    const_value_t eval_const_expr(const node_t *expr, bool is_annotated = false);
    // 二項演算の定数式を計算する (両辺は計算済み)
    static const_value_t eval_const_binop(const node_t *expr, const const_value_t &l, const const_value_t &r);
    static long long const_symbol_value(const symbol_t *sym);   // const変数のシンボルが保持する値を型に応じて解釈して返す
    static int calc_array_words(const type_t &type);        // 配列が占有するワード数を計算する
    // 宣言ノードの型を確定させる (構造体型なら構造体定義を解決し，配列なら要素数を計算して畳み込む．確定済みなら何もしない)
    // 後方の宣言も解決できるよう，宣言順によらず必要になった時点で呼ばれる
    void resolve_decl_type(node_t *decl);
    void resolve_struct_def(const std::string &name);       // 構造体定義のメンバ構成を確定させて登録する (登録済みなら何もしない)
    // グローバルのconst変数を名前から解決してシンボルを返す (値が未確定なら計算して登録する．該当する宣言がなければnullptr)
    const symbol_t *resolve_global_const(const std::string &name);
    void begin_resolving(const node_t *decl);               // 宣言の解決を始める (解決中の宣言に再び到達したら循環参照としてエラー)
    void end_resolving(const node_t *decl);                 // 宣言の解決を終える
    // 構造体型の変数1つ分(配列宣言ならその配列全体分)のアドレスを確保し，シンボル(symbol_t)を生成して返す
    // decl: 構造体変数の宣言ノード(型・変数名・配列サイズ式を持つ)．location: グローバル/ローカルの区別
    // (シンボル表への格納自体は呼び出し元(collect_globals/analyze_local_decl)がグローバル/ローカルの
    //  区別に応じて行うため，この関数はシンボルの生成・アドレス確保だけに専念する．
    //  配列サイズを定数式から計算し，宣言ノードの子を計算済みの数値に置き換える(畳み込む)ため，
    //  declの中身を書き換える必要があり，読み取り専用にはできない)
    symbol_t *register_struct_var(node_t *decl, location_t location);
    // const変数の初期化子を定数式として計算し，値を持つシンボル(置き場所LOC_CONST)を生成して返す
    // (register_struct_varと同じく，シンボル表への格納はグローバル/ローカルの区別を知る呼び出し元が行う)
    symbol_t *register_const_var(const node_t *decl);
    // 型に構造体名が現れる場合(ポインタの指す先・関数ポインタの引数と戻り値を含む)，その構造体が定義済みであることを確かめる
    void check_struct_exists(const type_t &type, const loc_t &loc) const;
    // mainの定義が，出力先で許す形(ROMはvoid main(void)，実行ファイルはint main(void)かint main(int, char **))であることを確かめる
    void check_main_signature(const node_t *func) const;
    // ポインタ型のグローバル変数の初期化子が，コンパイル時に値が決まる番地の式であることを確かめる
    // (変数の値・ローカル変数の番地・関数呼び出しを使う初期化子はエラーにする)
    void check_global_pointer_inits();
    // コンパイル時に値が決まる番地の式(nullptr・グローバル変数や関数の番地と，それに整数定数を足し引きした式，
    // およびそれらや整数定数をポインタへキャストした式)かを返す
    static bool is_address_constant(const node_t *expr);
    // 番地がコンパイル時に決まる左辺値(グローバル変数と，その定数の添字の要素・メンバ)かを返す
    static bool is_static_lvalue(const node_t *expr);
    // 値がコンパイル時に決まる整数の式かを返す (名前解決・定数の埋め込みを終えた式を対象にする)
    static bool is_integer_constant(const node_t *expr);
    void analyze_functions();                               // 5パス目: 各関数本体を検査する
    void analyze_block(node_t *block);                      // ブロックを検査する (新しいスコープを積む)
    void analyze_stmt(node_t *stmt);                        // 文を検査する
    void analyze_switch(node_t *stmt);                      // switch文を検査する
    void analyze_asm(node_t *stmt);                         // asm文を検査し，入力の値を求める (関数名の入力は呼び出しグラフに加える)
    // グローバル変数の番地を表す式(配列名・メンバ配列名・&左辺値と，それらに整数定数を足し引きした式)の番地を求める
    // (名前解決を終えた式を対象にし，求められない式はlocの位置でエラーにする)
    long long eval_global_address(const node_t *expr, const loc_t &loc);
    // グローバル変数と，その定数の添字の要素・メンバの番地を求める (求められない左辺値はlocの位置でエラーにする)
    long long eval_global_lvalue_address(const node_t *expr, const loc_t &loc);
    void analyze_local_decl(node_t *decl);                  // ローカル変数宣言を検査し登録する
    void analyze_expr(node_t *expr);                        // 式を検査し名前解決・型注釈する
    // 評価した結果の値(整数・ポインタ)を使う式(代入の右辺・引数・戻り値・演算のオペランド等)を検査する
    // (値を持たないvoid・構造体(構造体の代入式を含む)をエラーにし，配列は先頭要素へのポインタとして型を書き込む)
    void analyze_value(node_t *expr);
    // 式文，およびfor文の更新部に書いた式(副作用のために評価し，求まった値はどこにも使わない式)を検査する
    // (式全体がvoidであることと構造体の代入式は許し，それ以外の構造体をエラーにし，配列は先頭要素へのポインタとして型を書き込む)
    void analyze_discarded(node_t *expr);
    // 構造体を写す元の式(構造体の代入の右辺・構造体変数の初期化子)を検査し名前解決・型注釈する
    // (型dstと同じ型の構造体でなければエラー．contextはエラーメッセージ用の写す操作の種類)
    void analyze_struct_source(node_t *src, const type_t &dst, const std::string &context);
    // 書き込み先・番地の取得対象になる式(左辺値)を検査し名前解決・型注釈する (値を読む側の検査は行わない)
    void analyze_lvalue(node_t *expr);
    // 実行ファイル用に解析する場合に，ハードウェア変数の読み書きをエラーにする
    // (実行ファイルのプロセスはユーザーモードで動くため．ユーザーモードでは，SP以外のハードウェア変数の読み書きは例外になり，SPはコンパイラがスタックフレームに使う)
    void check_register_access(const symbol_t *sym, const node_t *expr) const;
    void analyze_call(node_t *expr);                        // 関数呼び出し(直接・関数ポインタ経由)を検査する
    void analyze_binop(node_t *expr);                       // 二項演算を検査し，結果の型を注釈する
    // 構造体のメンバを名前から探す (見つからなければexprの位置でエラー)
    const struct_member_t &find_member(const std::string &struct_name, const node_t *expr) const;
    type_t func_pointer_type(const std::string &name) const;  // その関数を指す関数ポインタの型を返す
    // 式srcの値を，型dstの格納先(代入・初期化する変数，関数の引数，戻り値)へ格納できるか検査する
    // 格納先の型と値の型のどちらかがポインタ(nullptrを含む)の場合に，ポインタと整数の取り違えと，
    // 指す先の型の違いをエラーにする(整数どうしは型が異なっても格納できる)．contextはエラーメッセージ用の格納の種類
    static void check_assignable(const type_t &dst, const node_t *src, const std::string &context);
    static bool is_same_type(const type_t &a, const type_t &b);   // 2つの型が(ポインタの指す先を含め)同じかを返す
    // streq/strcopyに共通する引数検査を行う (builtin_nameはエラーメッセージ用の関数名)
    void check_char_array_operand(node_t *target, const std::string &builtin_name);
    // 演算の対象がスカラー(整数またはポインタ)であることを検査する (operationはエラーメッセージ用の演算名)
    static void check_scalar_operand(const node_t *target, const std::string &operation);
    const symbol_t *lookup_symbol(const std::string &name) const;  // 名前からシンボルを探す (スコープ→グローバル)
    // 変数1つ分の領域を確保し，その先頭のオフセット(ローカル)または絶対番地(グローバル)を返す
    // (グローバルは置き始める番地から上へ，ローカルは関数ごとにフレーム内のローカル変数領域の先頭から確保する)
    int alloc_var(int bytes, location_t location);
};
