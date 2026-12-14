#include <algorithm>
#include <set>
#include <vector>

#include "analyzer.hpp"

// ハードウェア変数の定義表
// 公開するのは，CPU内部レジスタと，ボード上の周辺機器を操作するレジスタである．どちらも，変数として読み書きするのはカーネルモードで動くQosmosだけである．
// 表の番号は，各レジスタのレジスタ番号である．
// 読み書き可否は，表の各レジスタをカーネルモードのCPUの命令で読み出せるか・書き込めるかに合わせる．
// 型は，どのレジスタも番地・大きさ・サイクル数・状態を表すビット列のいずれかで負の値を持たないため，全てunsigned int
static const std::vector<symbol_t> g_hw_vars = {
    // 名前        型                置き場所       番号   読み   書き
    {"SP",        {BASE_INT, false}, LOC_REGISTER, 0x10, true,  true},   // スタックポインタ
    {"KENTRY",    {BASE_INT, false}, LOC_REGISTER, 0x11, true,  true},   // システムコールハンドラの番地
    {"KRET",      {BASE_INT, false}, LOC_REGISTER, 0x12, true,  true},   // カーネルモードからの戻り先
    {"UBASE",     {BASE_INT, false}, LOC_REGISTER, 0x13, true,  true},   // ユーザーモードの領域の先頭の番地
    {"USIZE",     {BASE_INT, false}, LOC_REGISTER, 0x14, true,  true},   // ユーザーモードの領域の大きさ
    {"EENTRY",    {BASE_INT, false}, LOC_REGISTER, 0x15, true,  true},   // 例外ハンドラの番地
    {"ECAUSE",    {BASE_INT, false}, LOC_REGISTER, 0x16, true,  false},  // 例外の原因
    {"IENTRY",    {BASE_INT, false}, LOC_REGISTER, 0x17, true,  true},   // 割り込みハンドラの番地
    {"TINTERVAL", {BASE_INT, false}, LOC_REGISTER, 0x18, true,  true},   // 割り込み周期(クロックのサイクル数．0なら割り込まない)
    {"TCOUNT",    {BASE_INT, false}, LOC_REGISTER, 0x19, true,  true},   // タイマーが数えたサイクル数
    {"BTN",       {BASE_INT, false}, LOC_REGISTER, 0x20, true,  false},  // タクトスイッチ
    {"DIPSW",     {BASE_INT, false}, LOC_REGISTER, 0x21, true,  false},  // DIPスイッチ
    {"LED",       {BASE_INT, false}, LOC_REGISTER, 0x22, false, true},   // LED
    {"RGBLED",    {BASE_INT, false}, LOC_REGISTER, 0x23, false, true},   // RGB LED
    {"PMOD_A",    {BASE_INT, false}, LOC_REGISTER, 0x24, false, true},   // Pmod A
    {"PMOD_B",    {BASE_INT, false}, LOC_REGISTER, 0x25, false, true},   // Pmod B
    {"ETH_SPI",   {BASE_INT, false}, LOC_REGISTER, 0x26, true,  true},   // Ethernetモジュール(W5100S)のSCK，MISO，MOSI，CSn，RSTn，INTn(Arduinoピン AR8～AR13)
    {"AR_I2C",    {BASE_INT, false}, LOC_REGISTER, 0x27, false, true},   // A，AR_SDA，AR_SCL
    {"AR0_7",     {BASE_INT, false}, LOC_REGISTER, 0x28, false, true},   // Arduinoピン AR0～AR7
    {"AR_SPI",    {BASE_INT, false}, LOC_REGISTER, 0x2a, true,  true},   // AR_MISO，AR_SCK，AR_MOSI，AR_SS
    {"GPIO8_15",  {BASE_INT, false}, LOC_REGISTER, 0x2e, false, true},   // GPIO8～15
    {"GPIO16_23", {BASE_INT, false}, LOC_REGISTER, 0x2f, false, true},   // GPIO16～23
    {"GPIO24_26", {BASE_INT, false}, LOC_REGISTER, 0x30, false, true},   // GPIO24～26
    {"UART",      {BASE_INT, false}, LOC_REGISTER, 0x31, true,  true},   // USBのシリアル通信(PSのUART0)の送受信
};

// 値を32ビットで折り返し，符号付きなら-2147483648〜2147483647，符号なしなら0〜4294967295の範囲に正規化する
static long long wrap32(long long value, bool is_signed) {
    const long long bits = value & 0xFFFFFFFFLL;   // 下位32ビット
    // 符号付きで最上位ビットが立っている場合は負の値として解釈する
    if (is_signed && bits > 0x7FFFFFFFLL) return bits - 0x100000000LL;
    return bits;
}

// 整数の値を整数型typeへ変換した値を返す
// (8/16ビットの型は下位ビットへ切り詰めてから，符号付きなら符号拡張・符号なしならゼロ拡張し，32ビットの型は折り返す)
static long long convert_integer(long long value, const type_t &type) {
    int bits;   // 型のビット幅
    switch (type.base) {
        case BASE_CHAR:  bits = 8;  break;
        case BASE_SHORT: bits = 16; break;
        case BASE_INT:   return wrap32(value, type.is_signed);
        // 整数型以外が渡された場合 (呼び出し側の誤りのため，値を返さず内部エラーにする)
        default:
            throw std::string("compiler error: unsupported integer type in conversion");
    }
    const long long low = value & ((1LL << bits) - 1);   // 下位ビットへ切り詰めた値
    // 符号付きで最上位ビットが立っている場合は負の値として解釈する
    if (type.is_signed && low >= (1LL << (bits - 1))) return low - (1LL << bits);
    return low;
}

// 整数リテラルの値がint型になるかを返す (intで表せない0x80000000以上の値は16進でのみ書け，unsigned intになる)
static bool is_signed_literal(long long value) {
    return value <= 0x7FFFFFFFLL;
}

// 整数昇格後の型が符号付き(int)かどうかを返す
// 演算のオペランドは意味解析で値として検査済みのため，整数かポインタ(配列は先頭要素へのポインタに変換済み)に限られる
bool is_promoted_signed(const type_t &type) {
    // ポインタ・nullptrでないこと (番地は符号なしの値として比較する)
    return !is_pointer_like(type)
        // かつ，次のいずれかであること
        && (type.is_signed              // 符号付きの型 (signed int等)
            || type.base != BASE_INT);  // char/short (符号の有無によらずintへ昇格する)
}

// 値がポインタ(関数ポインタ・nullptrを含む)として扱われるかどうかを返す
bool is_pointer_like(const type_t &type) {
    return is_pointer_value(type) || type.base == BASE_NULLPTR;
}

// 二項演算を符号付きで行うかどうかを，各オペランドの昇格後の型が符号付きかどうかから返す
static bool is_signed_operation_by_signs(const std::string &op, bool is_lhs_signed, bool is_rhs_signed) {
    // シフトは左オペランドの型に従う (シフト量の型は結果に影響しない)
    if (op == "<<" || op == ">>") return is_lhs_signed;
    return is_lhs_signed && is_rhs_signed;
}

// 二項演算を符号付きで行うかどうかを返す
bool is_signed_operation(const std::string &op, const type_t &lhs, const type_t &rhs) {
    return is_signed_operation_by_signs(op, is_promoted_signed(lhs), is_promoted_signed(rhs));
}

// エラーメッセージに表示する，ソースに書かれた形の名前を返す
// staticを付けた宣言の名前は，意味解析が「元の名前.ファイルの番号」の形(以下，番号付きの名前)へ置き換えている．
// 名前を'.'で部分に分け，数字だけの部分(ファイルの番号)を除いてつなぎ直す
// (識別子は数字で始まらないため，数字だけの部分はファイルの番号に限られる)
std::string source_name(const std::string &name) {
    std::string result;     // 取り除いた後の名前
    std::size_t begin = 0;  // 現在の部分の先頭位置

    // '.'で分けた部分ごとに，数字だけの部分を除いて残す
    // (メンバを含む表示用の名前「変数名.メンバ名」では，ファイルの番号が名前の末尾ではなく変数名の直後に入ってしまうため，
    //  すべての部分を調べる)
    while (true) {
        const std::size_t dot = name.find('.', begin);             // 現在の部分の後ろの'.'の位置 (なければnpos)
        const std::string part = name.substr(begin, dot - begin);  // 現在の部分

        // 数字だけの部分でなければ，前に残した部分との間に'.'を補って残す
        if (!std::all_of(part.begin(), part.end(), [](char c) { return '0' <= c && c <= '9'; })) {
            // 前に残した部分があれば，'.'を補う
            if (!result.empty()) result += ".";
            result += part;
        }
        // 最後の部分なら終える
        if (dot == std::string::npos) break;
        begin = dot + 1;
    }
    return result;
}

// 部分木の中で，置き換え表にある名前を持つノードの名前を番号付きの名前へ置き換える
// 構造体名・列挙型名はstaticを付けられずプログラム全体で共有し，構造体のメンバ名は構造体ごとの名前空間にあるため置き換えない
static void rename_identifiers(node_t *node, const std::map<std::string, std::string> &numbered_names) {
    // 変数・関数の名前を持つノードなら，置き換え表にある名前を番号付きの名前へ置き換える
    if (// 関数定義
        node->kind == ND_FUNC_DEF
        // 変数宣言 (ローカル変数・引数を含む)
        || node->kind == ND_VAR_DECL
        // 変数参照
        || node->kind == ND_VAR
        // 名前で添字を付ける配列要素
        || node->kind == ND_ARRAY_ACCESS
        // 値を省略した列挙子の初期化子 (直前の列挙子を名前で指す)
        || node->kind == ND_ENUM_NEXT) {
        const auto found = numbered_names.find(node->sval);  // 名前に対応する番号付きの名前
        if (found != numbered_names.end()) node->sval = found->second;
    }
    // 子を順に置き換える
    for (node_t *child : node->children) {
        // 構造体定義のメンバ宣言の場合 (メンバ名は置き換えず，配列の要素数の式だけを置き換える)
        if (node->kind == ND_STRUCT_DECL) {
            for (node_t *size_expr : child->children) rename_identifiers(size_expr, numbered_names);
            continue;
        }
        // それ以外の子は，部分木全体を置き換える
        rename_identifiers(child, numbered_names);
    }
}

// 1つ目のファイルが，2つ目のファイルを直接または別のファイルを経由して取り込んでいるかを返す
static bool includes_file(const include_graph_t &include_graph, const std::string &from, const std::string &to) {
    std::set<std::string> visited;          // 取り込み先をたどったファイル
    std::vector<std::string> pending{from}; // 取り込み先をたどる予定のファイル

    // 1つ目のファイルから取り込み先を順にたどる
    while (!pending.empty()) {
        const std::string file = pending.back();  // 取り込み先をたどるファイル
        pending.pop_back();
        // 取り込み先をたどったファイルなら飛ばす (取り込みは#pragma onceを書いたファイルを通して循環しうるため)
        if (!visited.insert(file).second) continue;
        const auto found = include_graph.find(file);  // そのファイルの取り込み先
        // 何も取り込まないファイルなら飛ばす
        if (found == include_graph.end()) continue;
        // 2つ目のファイルを取り込んでいれば終える
        if (found->second.count(to)) return true;
        pending.insert(pending.end(), found->second.begin(), found->second.end());
    }
    return false;
}

// コンストラクタ: ASTと，ファイルごとの取り込み先と，Qosmosの実行ファイル用に解析するかどうかと，
// グローバル変数・文字列リテラルを置き始める番地を受け取る
Analyzer::Analyzer(node_t *root, const include_graph_t &include_graph, bool is_bin_mode, int global_base)
    : root_(root), include_graph_(include_graph), is_bin_mode_(is_bin_mode), global_base_(global_base), global_size_(0), local_size_(0) {}

// 意味解析を実行してシンボルテーブルを返す
std::map<std::string, const symbol_t *> Analyzer::operator()() {
    // ハードウェア変数をあらかじめシンボルテーブルに登録する (静的領域の実体を直接指す)
    for (const symbol_t &hw : g_hw_vars) {
        this->symbols_[hw.name] = &hw;
    }

    // 1パス目: staticを付けた宣言の名前を集め，ファイルごとに一意な名前を決める
    this->collect_static_names();

    // 2パス目: staticの名前を一意な名前へ置き換えながら，グローバル宣言の索引を作り，名前の重複を検査する
    this->index_global_decls();
    // 3パス目: 型に現れる列挙型名が定義済みか確かめる (列挙型名は宣言順によらず参照できるため，すべての定義を索引に加えた後に行う)
    this->check_enum_names(this->root_);

    // 4パス目: const変数・構造体定義・グローバル変数の登録と関数名の収集を行う
    this->collect_globals();
    // ポインタ型のグローバル変数の初期化子を検査する (後方で宣言された変数・関数の番地も使えるよう，全グローバル変数の登録後に行う)
    this->check_global_pointer_inits();

    // プログラムの開始点となるmain関数が必要
    if (this->func_names_.find("main") == this->func_names_.end()) {
        throw std::string("compiler error: 'main' function is not defined");
    }

    // 5パス目: 各関数本体を検査する
    // (関数呼び出しの式とasm文の検査が，通りがけに全関数の呼び出し先を呼び出しグラフへ記録する．
    //  ここまで完了した時点で，どの関数がどの関数を呼ぶかの記録がすべて出揃っている)
    this->analyze_functions();

    // 関数ポインタを通した呼び出しは呼び出し先が実行時に決まるため，番地を取得された関数のうち，呼び出した関数ポインタと
    // 型が一致するものを呼びうるものとして呼び出しグラフに加える (スタック使用量を少なく見積もらないため)
    // 型が異なる関数は，言語仕様によりその関数ポインタへ格納できず，呼ばれることがないため加えない
    // (整数を経由したキャストでは格納できてしまうが，型が食い違う呼び出しの結果は保証しない)
    // 関数ポインタを通した呼び出しを含む関数(呼び出し元)ごとに調べる
    for (const auto &[caller, call_types] : this->indirect_call_types_) {
        // 呼び出し元が行う関数ポインタを通した呼び出しごとに，呼び出した関数ポインタの型を調べる
        for (const type_t &call_type : call_types) {
            // 番地を取得された関数ごとに，呼び出した関数ポインタと型が一致するかを調べる
            for (const std::string &func : this->addr_taken_funcs_) {
                // 呼び出した関数ポインタと，関数を指す関数ポインタの型が一致する場合
                if (Analyzer::is_same_type(call_type, this->func_pointer_type(func))) {
                    this->call_graph_[caller].insert(func);
                }
            }
        }
    }

    // グローバル変数・文字列リテラルだけで，置き場所(ROM用はカーネル用の範囲，実行ファイル用は実行ファイル用の範囲)を
    // 使い切っていないか確認する
    // (ROM用のスタックと合わせた容量の検査と，実行ファイル用の命令列・スタックと合わせた容量の検査は，それらの大きさが確定するコード生成の後で行う)
    // 実行ファイル用の場合
    if (this->is_bin_mode_ && this->global_size_ > EXEC_AREA_SIZE) {
        throw std::string("compiler error: global variables (")
              + std::to_string(this->global_size_) + " bytes) exceed area for executable ("
              + std::to_string(EXEC_AREA_SIZE) + " bytes)";
    }
    // ROM用の場合
    if (!this->is_bin_mode_ && this->global_size_ > KERNEL_MEMORY_SIZE) {
        throw std::string("compiler error: global variables (")
              + std::to_string(this->global_size_) + " bytes) exceed kernel memory ("
              + std::to_string(KERNEL_MEMORY_SIZE) + " bytes)";
    }

    return this->symbols_;
}

// コード生成が参照する解析結果を返す
analysis_result_t Analyzer::result() const {
    return {this->func_params_, this->struct_defs_, this->func_local_sizes_,
            this->call_graph_, this->global_size_, this->is_bin_mode_};
}

// 変数1つ分の領域を確保し，その先頭のオフセット(ローカル)または絶対番地(グローバル)を返す
// ローカル変数はスタックフレーム上に確保するため，関数ごとにフレーム内のローカル変数領域の
// 先頭から数えたオフセットを割り当てる(実際の番地は実行時のSPに応じて決まる)
int Analyzer::alloc_var(int bytes, location_t location) {
    // フレーム上に置く変数の場合
    if (location == LOC_LOCAL) {
        const int offset = this->local_size_;   // 確保する領域のローカル変数領域内でのオフセット
        this->local_size_ += bytes;
        return offset;
    }
    // 絶対番地に置く変数の場合
    if (location == LOC_GLOBAL) {
        this->global_size_ += bytes;
        // 置き始める番地から上へ詰める
        return this->global_base_ + this->global_size_ - bytes;
    }
    // 領域を確保しない置き場所(レジスタ直結・コンパイル時定数等)を渡された場合
    throw std::string("compiler error: cannot allocate memory for this kind of variable");
}

// 1パス目: staticを付けた宣言の名前を集め，ファイルごとに一意な番号付きの名前「元の名前.ファイルの番号」を決める
// 識別子は'.'を含まないため，番号付きの名前はほかの宣言の名前と重ならない．
// 同じファイルで後方に宣言したstaticを前方から参照できるよう，置き換えを始める前に全ファイル分を集めておく
void Analyzer::collect_static_names() {
    std::map<std::string, int> file_numbers;  // staticを付けた宣言を含むファイル名→ファイルの番号 (出現順に0から振る)

    // staticを付けた宣言ごとに，番号付きの名前を決める
    for (const node_t *child : this->root_->children) {
        if (!child->is_static) continue;
        // ハードウェア変数と同じ名前の場合
        // (名前の重複は置き換えた後の名前で検査するため，置き換える前のここで検査する)
        if (this->symbols_.count(child->sval)) {
            throw std::string("compiler error: redefinition of '") + child->sval
                  + "' at " + loc_to_string(child->loc);
        }
        const std::string &file = child->loc.file;  // 宣言を書いたファイル
        // そのファイルで最初に出会ったstaticの宣言なら，ファイルの番号を振る
        if (!file_numbers.count(file)) {
            const int number = static_cast<int>(file_numbers.size());  // 振るファイルの番号
            file_numbers[file] = number;
        }
        // 宣言を書いたファイルの置き換え表に，番号付きの名前を登録する
        this->numbered_names_[file][child->sval] = child->sval + "." + std::to_string(file_numbers[file]);
        // 取り込み元のstaticとの衝突を検査できるよう，名前ごとにstaticの宣言を控える
        this->static_decls_[child->sval].push_back(child);
    }
}

// 2パス目: プログラム直下の宣言ごとに，staticの名前を番号付きの名前へ置き換え，宣言の索引を作り，名前の重複を検査する
// 宣言を書いたファイルの中にある同じ名前の識別子は，ローカル変数・引数の宣言を含めてすべて番号付きの名前へ置き換える．
// これにより以降のパスはファイルを区別せず名前だけで解決でき，ほかのファイルからはstaticを付けた宣言を参照できない．
// 後方で宣言された変数・構造体を宣言順によらず解決できるよう，宣言ノードを名前から引けるようにしておく．
// 変数(const変数・列挙子を含む)・関数・ハードウェア変数・構造体名・列挙型名・typedef名はすべて同じ名前空間にあり，互いに同じ名前にできない．
// typedef名とほかの名前の重複は，ハードウェア変数との重複だけをこの関数が検査し，それ以外を構文解析が検査する．
// 構造体名・列挙型名・列挙子・typedef名はプログラム全体で共有するため，staticを付けた宣言とも，ファイルによらず同じ名前にできない．
// staticを付けた宣言は番号付きの名前へ置き換えてあるため，変数・関数の宣言を検査する時点では構造体名・列挙型名と一致しない．
// そのため，staticを付けた宣言と構造体名・列挙型名の重複は，構造体・列挙型の定義を検査する際に，置き換える前の名前で調べる
void Analyzer::index_global_decls() {
    for (node_t *child : this->root_->children) {
        // staticを付けていない変数・関数の宣言なら，取り込み元のstaticの宣言と同じ名前でないか検査する
        // 構造体・列挙型の定義とtypedefの宣言はここでは検査しない．staticの宣言との重複は，構造体・列挙型の定義の検査と構文解析が，
        // ファイルによらず検査するため
        if (!child->is_static && child->kind != ND_STRUCT_DECL && child->kind != ND_ENUM_DECL && child->kind != ND_TYPEDEF) {
            this->check_static_in_includer(child);
        }
        // 宣言を書いたファイルにstaticの宣言があれば，その名前を番号付きの名前へ置き換える
        // (取り込んだファイルは宣言と宣言の間で終わるため，1つの宣言はすべて同じファイルに書かれている)
        const auto found = this->numbered_names_.find(child->loc.file);  // 宣言を書いたファイルの置き換え表
        if (found != this->numbered_names_.end()) {
            rename_identifiers(child, found->second);
        }

        // typedefの宣言なら，typedef名がハードウェア変数と重複しないか検査する
        // (ほかの宣言との重複は，typedef名を型名として読む構文解析が，宣言の名前を読んだ時点で検査済み)
        if (child->kind == ND_TYPEDEF) {
            if (this->symbols_.count(child->sval)) {
                throw std::string("compiler error: redefinition of '") + child->sval
                      + "' as typedef at " + loc_to_string(child->loc);
            }
            continue;
        }
        // 構造体の定義なら，構造体名がほかの名前と重複しないか検査して登録する
        if (child->kind == ND_STRUCT_DECL) {
            // 同じ名前の構造体が定義済みなら，再定義としてエラーにする
            if (this->struct_decl_nodes_.count(child->sval)) {
                throw std::string("compiler error: redefinition of struct '") + child->sval
                      + "' at " + loc_to_string(child->loc);
            }
            // 同じ名前の列挙型が定義済みなら，エラーにする
            if (this->enum_names_.count(child->sval)) {
                throw std::string("compiler error: redefinition of enum '") + child->sval
                      + "' as struct at " + loc_to_string(child->loc);
            }
            // 同じ名前の変数・関数・ハードウェア変数が宣言済みなら，エラーにする
            if (this->is_value_name_declared(child->sval)) {
                throw std::string("compiler error: redefinition of '") + child->sval
                      + "' as struct at " + loc_to_string(child->loc);
            }
            this->struct_decl_nodes_[child->sval] = child;
            continue;
        }
        // 列挙型の定義なら，列挙型名がほかの名前と重複しないか検査して登録する
        // 列挙子は，この分岐では検査しない．構文木で列挙型の定義に続く変数宣言として，変数と同じく検査するためである
        if (child->kind == ND_ENUM_DECL) {
            // 同じ名前の列挙型が定義済みなら，再定義としてエラーにする
            if (this->enum_names_.count(child->sval)) {
                throw std::string("compiler error: redefinition of enum '") + child->sval
                      + "' at " + loc_to_string(child->loc);
            }
            // 同じ名前の構造体が定義済みなら，エラーにする
            if (this->struct_decl_nodes_.count(child->sval)) {
                throw std::string("compiler error: redefinition of struct '") + child->sval
                      + "' as enum at " + loc_to_string(child->loc);
            }
            // 同じ名前の変数・関数・ハードウェア変数が宣言済みなら，エラーにする
            if (this->is_value_name_declared(child->sval)) {
                throw std::string("compiler error: redefinition of '") + child->sval
                      + "' as enum at " + loc_to_string(child->loc);
            }
            this->enum_names_.insert(child->sval);
            continue;
        }

        // エラーメッセージに表示する宣言の種類を決める
        const std::string kind =
            // 列挙子なら列挙子
            child->is_enumerator ? "enumerator"
            // 列挙子でない変数(const変数を含む)なら変数
            : child->kind == ND_VAR_DECL ? "variable"
            // どちらでもなければ関数
            : "function";
        // 同じ名前の構造体が定義済みなら，エラーにする
        if (this->struct_decl_nodes_.count(child->sval)) {
            throw std::string("compiler error: redefinition of struct '") + source_name(child->sval)
                  + "' as " + kind + " at " + loc_to_string(child->loc);
        }
        // 同じ名前の列挙型が定義済みなら，エラーにする
        if (this->enum_names_.count(child->sval)) {
            throw std::string("compiler error: redefinition of enum '") + source_name(child->sval)
                  + "' as " + kind + " at " + loc_to_string(child->loc);
        }
        // 列挙子と同じ名前のstaticの宣言が，ほかのファイルにあれば，エラーにする
        // 同じファイルのstaticの宣言との重複は，列挙子とstaticの宣言が同じ番号付きの名前へ置き換えてあるため，名前の重複チェックで見つかる
        if (child->is_enumerator && this->static_decls_.count(child->sval)) {
            throw std::string("compiler error: static '") + child->sval + "' conflicts with enumerator at "
                  + loc_to_string(child->loc);
        }
        // 名前の重複チェック (変数・関数・ハードウェア変数の全てと衝突しないこと)
        if (this->symbols_.count(child->sval) || this->global_var_decls_.count(child->sval)
            || this->func_names_.count(child->sval)) {
            throw std::string("compiler error: redefinition of '") + source_name(child->sval)
                  + "' at " + loc_to_string(child->loc);
        }
        // 変数宣言(const変数を含む)の場合
        if (child->kind == ND_VAR_DECL) {
            this->global_var_decls_[child->sval] = child;
        } else {
            // 関数定義: 関数名と戻り値型を登録する
            this->func_names_[child->sval] = child->type;
        }
    }
}

// 変数(const変数・列挙子を含む)・関数・ハードウェア変数に，その名前のものが宣言済みかを返す
// staticを付けた宣言は，staticの名前を集める処理が集めた全ファイル分の元の名前で調べるため，宣言順とファイルによらず見つかる
bool Analyzer::is_value_name_declared(const std::string &name) const {
    // ハードウェア変数・変数・関数のいずれかに同じ名前のものがあるかを求める
    return
        // ハードウェア変数
        this->symbols_.count(name)
        // staticを付けていない変数(const変数・列挙子を含む)
        || this->global_var_decls_.count(name)
        // staticを付けていない関数
        || this->func_names_.count(name)
        // staticを付けた変数・関数
        || this->static_decls_.count(name);
}

// ローカル変数・引数の名前が，構造体名・列挙型名・列挙子と同じならエラーにする
// 構造体・列挙型の定義で付けた名前はプログラム全体で共有するため，シャドーイングを認めない
void Analyzer::check_not_struct_enum_name(const node_t *decl) const {
    // 同じ名前の構造体が定義済みなら，エラーにする
    if (this->struct_decl_nodes_.count(decl->sval)) {
        throw std::string("compiler error: '") + source_name(decl->sval) + "' is already declared as a struct at "
              + loc_to_string(decl->loc);
    }
    // 同じ名前の列挙型が定義済みなら，エラーにする
    if (this->enum_names_.count(decl->sval)) {
        throw std::string("compiler error: '") + source_name(decl->sval) + "' is already declared as an enum at "
              + loc_to_string(decl->loc);
    }
    // 同じ名前の列挙子が宣言済みなら，エラーにする
    const auto found = this->global_var_decls_.find(decl->sval);  // 同じ名前のグローバル変数の宣言
    if (// 同じ名前のグローバル変数が宣言済み
        found != this->global_var_decls_.end()
        // その宣言が列挙子
        && found->second->is_enumerator) {
        throw std::string("compiler error: '") + source_name(decl->sval) + "' is already declared as an enumerator at "
              + loc_to_string(decl->loc);
    }
}

// staticを付けていない宣言について，その宣言を書いたファイルを取り込んだファイルに，同じ名前のstaticの宣言があればエラーにする
void Analyzer::check_static_in_includer(const node_t *decl) const {
    // staticを付けていない宣言と同じ名前のstaticの宣言がなければ，検査を終える
    const auto found = this->static_decls_.find(decl->sval);  // 同じ名前のstaticの宣言の並び
    if (found == this->static_decls_.end()) return;

    // staticを付けていない宣言と同じ名前のstaticの宣言ごとに調べる (staticの宣言は，別々のファイルに1つずつありうる)
    for (const node_t *static_decl : found->second) {
        // staticの宣言を書いたファイルが，staticを付けていない宣言を書いたファイルを取り込んでいる場合
        if (// 2つの宣言を別のファイルに書いている (同じファイルに書いた宣言どうしは，名前の重複として検査する)
            static_decl->loc.file != decl->loc.file
            // staticの宣言を書いたファイルが，staticを付けていない宣言を書いたファイルを直接または間接に取り込んでいる
            && includes_file(this->include_graph_, static_decl->loc.file, decl->loc.file)) {
            throw std::string("compiler error: static '") + decl->sval
                  + "' conflicts with declaration in included file '" + decl->loc.file
                  + "' at " + loc_to_string(static_decl->loc);
        }
    }
}

// 3パス目: 部分木の中で，構文解析が型を持たせたノード(宣言・キャスト・sizeof)の型に現れる列挙型名が定義済みであることを確かめる
// 意味解析が型を注釈する前に呼ぶため，ほかのノードの型は列挙型名を持たない
void Analyzer::check_enum_names(const node_t *node) const {
    // このノードの型を確かめる
    this->check_enum_name(node->type, node->loc);
    // 子を順に確かめる (for文の省いた初期化部・条件部・更新部は空の子として並ぶため飛ばす)
    for (const node_t *child : node->children) {
        if (child != nullptr) this->check_enum_names(child);
    }
}

// 型(関数ポインタの戻り値型・引数型を含む)に現れる列挙型名が定義済みであることを確かめる (現れなければ何もしない)
void Analyzer::check_enum_name(const type_t &type, const loc_t &loc) const {
    // 列挙型(列挙型へのポインタを含む)で，その列挙型が定義されていない場合
    if (!type.enum_name.empty() && this->enum_names_.count(type.enum_name) == 0) {
        throw std::string("compiler error: use of undeclared enum '") + type.enum_name
              + "' at " + loc_to_string(loc);
    }
    // 関数ポインタの場合 (戻り値型・引数型にも列挙型が現れうる)
    if (type.base == BASE_FUNC) {
        // 戻り値型を確かめる
        this->check_enum_name(type.func_sig->return_type, loc);
        // 引数型を宣言順に確かめる
        for (const type_t &param_type : type.func_sig->param_types) {
            this->check_enum_name(param_type, loc);
        }
    }
}

// 宣言ノードの型を確定させる (確定済みなら何もしない)
// 構造体型なら構造体定義を解決し，配列なら要素数を文字列リテラルの長さ，または定数式から計算して畳み込む
void Analyzer::resolve_decl_type(node_t *decl) {
    // 型に現れる構造体が定義済みか確認する
    this->check_struct_exists(decl->type, decl->loc);
    // 構造体そのものの場合 (メンバ構成が確定しないとサイズを求められないため，先に構造体定義を解決する．
    //  構造体へのポインタは1ワードの番地であり，指す先の定義は解決しない．解決すると，自身を指すメンバ
    //  (struct Node *next)を持つ構造体の定義が自身に依存する循環になるため)
    if (decl->type.base == BASE_STRUCT && decl->type.pointer_depth == 0) {
        this->resolve_struct_def(decl->type.struct_name);
    }
    // スカラー，または要素数が確定済みの配列の場合
    // (スカラーは確定させる要素数を持たず，確定済みの配列は計算し直す必要がないため，これ以上何もしない．
    //  配列の要素数は正の値に限るため，0は未確定を表す)
    if (!decl->type.is_array || decl->type.array_size > 0) return;

    // サイズを省いた配列の場合 (子は初期化子の文字列リテラルであり，要素数は文字列長から決まるため，定数式を計算しない)
    if (decl->is_size_omitted) {
        // 文字列リテラルによる初期化: char msg[] = "hello";
        // char以外の配列(charへのポインタの配列を含む)の場合
        if (decl->type.base != BASE_CHAR || decl->type.pointer_depth > 0) {
            throw std::string("compiler error: string literal can only initialize char array at ")
                  + loc_to_string(decl->children[0]->loc);
        }
        // サイズは文字列長 + 1(ヌル終端)
        decl->type.array_size = static_cast<int>(decl->children[0]->sval.size()) + 1;
        return;
    }

    // サイズ明示の配列宣言: int table[10];
    this->begin_resolving(decl);
    const long long size = this->eval_const_expr(decl->children[0]).value;   // 配列の要素数
    // 要素数が正でない場合
    if (size <= 0) {
        throw std::string("compiler error: array size must be positive at ")
              + loc_to_string(decl->children[0]->loc);
    }
    // 要素数がintで表せない場合 (0x80000000以上の符号なしの値)
    if (size > 0x7FFFFFFFLL) {
        throw std::string("compiler error: array size is too large at ")
              + loc_to_string(decl->children[0]->loc);
    }
    decl->type.array_size = static_cast<int>(size);
    // サイズ式を畳み込み済みリテラルに置き換える
    node_t *folded = new node_t;
    folded->kind = ND_INT_LIT;
    folded->ival = size;
    folded->loc = decl->children[0]->loc;
    decl->children[0] = folded;
    this->end_resolving(decl);
}

// 構造体定義のメンバ構成を確定させ，struct_defs_に登録する (登録済みなら何もしない)
// メンバのオフセット(構造体先頭からのワード数)と構造体全体のワード数をここで確定させる
// 無名構造体に続けて即座に変数宣言されていた場合，その変数自体は別のND_VAR_DECLノードとして
// root_の子に並んでいる(パーサが生成)ため，ここでは構造体定義(ND_STRUCT_DECL)だけを扱えばよく，
// 変数宣言側はグローバル変数の登録が通常の構造体変数宣言と同じ経路で処理する
void Analyzer::resolve_struct_def(const std::string &name) {
    // 構造体定義が登録済みの場合 (メンバ構成は確定済みで，同じ定義を計算し直す必要がないため，これ以上何もしない)
    if (this->struct_defs_.count(name)) return;

    const node_t *decl = this->struct_decl_nodes_.at(name);   // 構造体定義ノード
    // 構造体定義の解決を始める (メンバの配列サイズがこの構造体自身に依存する循環参照を検出する)
    this->begin_resolving(decl);

    // メンバがない状態から構造体定義を組み立てる
    struct_def_t def;
    def.total_words = 0;

    // メンバを宣言順に登録し，構造体先頭からのオフセットを決める
    for (node_t *member : decl->children) {
        for (const struct_member_t &registered : def.members) {
            // 登録済みのメンバと同じ名前の場合
            if (registered.name == member->sval) {
                throw std::string("compiler error: duplicate member '") + member->sval
                      + "' in '" + struct_type_name(name) + "' at " + loc_to_string(member->loc);
            }
        }

        // 配列メンバのサイズを定数式として確定する (変数宣言の配列サイズと同じ扱い)
        this->resolve_decl_type(member);

        const int words = member->type.is_array ? Analyzer::calc_array_words(member->type) : 1;   // メンバが占めるワード数
        // それまでのメンバの合計ワード数をオフセットとしてメンバを登録し，合計ワード数を進める
        def.members.push_back({member->sval, member->type, def.total_words});
        def.total_words += words;
    }

    // 組み立てた構造体定義を登録し，解決を終える
    this->struct_defs_[name] = def;
    this->end_resolving(decl);
}

// グローバルのconst変数を名前から解決してシンボルを返す (値が未確定なら初期化子を計算して登録する)
// 該当するグローバルのconst変数の宣言がなければnullptrを返す
const symbol_t *Analyzer::resolve_global_const(const std::string &name) {
    const auto it = this->global_var_decls_.find(name);
    // 該当する宣言がない，または通常の変数の宣言の場合 (解決すべきconst変数がないため，これ以上何もしない)
    if (it == this->global_var_decls_.end() || !it->second->type.is_const) return nullptr;

    node_t *decl = it->second;   // const変数の宣言ノード
    // 値が未確定の場合 (確定済みなら登録済みのシンボルをそのまま返す)
    if (decl->sym == nullptr) {
        this->begin_resolving(decl);
        symbol_t *sym = this->register_const_var(decl);
        this->symbols_[name] = sym;
        decl->sym = sym;
        this->end_resolving(decl);
    }
    return decl->sym;
}

// 宣言の解決を始める
// 解決中の宣言に再び到達した場合は，宣言の型・値が自身に依存しているため循環参照としてエラーにする
void Analyzer::begin_resolving(const node_t *decl) {
    // 解決中の宣言に再び到達した場合
    if (this->resolving_decls_.count(decl)) {
        // エラーメッセージに表示する宣言名を決める (無名構造体の内部名はソースに現れないため，ソースに書いた形の型名にする)
        const std::string type_name = struct_type_name(decl->sval);   // 構造体定義ならソースに書いた形の型名
        const std::string name =
            // typedef名を付けていない無名構造体なら，無名であることを示す
            (decl->kind == ND_STRUCT_DECL && type_name == "anonymous struct") ? type_name
            // typedef名を付けた無名構造体なら，typedef名
            : (decl->kind == ND_STRUCT_DECL && decl->sval[0] == '$') ? "'" + type_name + "'"
            // どちらでもなければ，宣言の名前
            : "'" + source_name(decl->sval) + "'";
        throw std::string("compiler error: circular reference in declaration of ") + name
              + " at " + loc_to_string(decl->loc);
    }
    this->resolving_decls_.insert(decl);
}

// 宣言の解決を終える
void Analyzer::end_resolving(const node_t *decl) {
    this->resolving_decls_.erase(decl);
}

// 構造体型の変数1つ分(配列宣言ならその配列全体分)のアドレスを確保し，シンボルを生成して返す
// (シンボル表への格納自体はグローバル用のcollect_globals・ローカル用のanalyze_local_declが
//  それぞれ自分のシンボル表(symbols_・scopes_)へ行うため，この関数ではまだ行わない)
symbol_t *Analyzer::register_struct_var(node_t *decl, location_t location) {
    // 宣言されている構造体の定義と，構造体配列なら要素数を確定させる (通常の配列宣言のサイズ指定と同じ扱い)
    this->resolve_decl_type(decl);
    const int element_count = decl->type.is_array ? decl->type.array_size : 1;   // 配列の要素数 (配列でなければ1)

    // 構造体1個分のワード数×要素数ぶんの領域を確保し，メンバ構成込みの型情報を持つシンボルを生成する
    // (各メンバは配列を含めワード単位で確保し，char・shortのスカラーメンバも1ワードを占める)
    const int bytes = this->struct_defs_.at(decl->type.struct_name).total_words * 4 * element_count;   // 確保するバイト数
    symbol_t *sym = new symbol_t{decl->sval, decl->type, location, this->alloc_var(bytes, location), true, true};
    // 生成したシンボルは，呼び出し元がグローバル/ローカルいずれかのシンボル表へ格納する
    return sym;
}

// const変数の初期化子を定数式として計算し，値を持つシンボルを生成して返す
// メモリ番地は割り当てず，値は参照箇所(analyze_exprのND_VAR)で整数リテラルとして埋め込まれる
symbol_t *Analyzer::register_const_var(const node_t *decl) {
    const node_t *init = decl->children[0];   // 初期化子の式
    // 初期化子の値を，値を省略した列挙子とそれ以外の場合に分けて求める
    // (列挙子の値はintの範囲を超えても折り返さず，型の範囲の検査でエラーにする)
    const long long value =
        // 値を省略した列挙子の場合: 直前の列挙子の値に1を足した値
        (init->kind == ND_ENUM_NEXT) ? Analyzer::const_symbol_value(this->resolve_global_const(init->sval)) + 1
        // それ以外の場合: 初期化子を定数式として計算した値
        : this->eval_const_expr(init).value;

    // 値を宣言した型の範囲に収める (範囲外の値を黙って切り詰めると，同じ型の通常の変数と値が食い違うため)
    long long min_value;   // 宣言した型で表せる最小値
    long long max_value;   // 宣言した型で表せる最大値
    switch (decl->type.base) {
        case BASE_CHAR:  min_value = -128LL;        max_value = 127LL;        break;
        case BASE_SHORT: min_value = -32768LL;      max_value = 32767LL;      break;
        case BASE_INT:   min_value = -2147483648LL; max_value = 2147483647LL; break;
        default:
            throw std::string("compiler error: unsupported const variable type at ")
                  + loc_to_string(decl->loc);
    }
    // 符号なし型の場合は，0〜(2^ビット幅-1)の範囲にする (符号付きの最大値の2倍+1が2^ビット幅-1になる)
    if (!decl->type.is_signed) {
        max_value = max_value * 2 + 1;
        min_value = 0;
    }
    // 値が型の範囲外の場合
    if (value < min_value || value > max_value) {
        throw std::string("compiler error: value of const variable '") + source_name(decl->sval)
              + "' is out of range for its type at " + loc_to_string(init->loc);
    }

    // 値は32ビットのビット列としてintに保持し，読み出す際に型に応じて解釈する(const_symbol_value)
    // 読み取り専用のシンボルにすることで，代入・++/--・strcopy等の書き込みを既存の検査でエラーにする
    const int bits = static_cast<int>(static_cast<unsigned int>(value));   // 値の32ビットのビット列
    return new symbol_t{decl->sval, decl->type, LOC_CONST, bits, true, false};
}

// const変数のシンボルが保持する32ビットのビット列を，型に応じた値として返す
long long Analyzer::const_symbol_value(const symbol_t *sym) {
    // unsigned intは最上位ビットが立っていても正の値として解釈する (unsigned char/shortは常にintの正の範囲に収まる)
    if (!is_promoted_signed(sym->type)) {
        return static_cast<unsigned int>(sym->address);
    }
    return sym->address;
}

// 4パス目: プログラム直下を宣言順に走査し，const変数・構造体定義・グローバル変数の登録と関数名の収集を行う
// 先に全グローバルを登録することで，関数本体からの前方参照(後ろで宣言された変数の使用)を可能にする．
// 後方の宣言が先に参照された場合，その宣言はこの走査で到達するより前に参照した時点で解決済みになっている
// (名前の重複はグローバル宣言の索引を作る際に検査済み)
void Analyzer::collect_globals() {
    for (node_t *child : this->root_->children) {
        // 構造体定義: メンバ構成を確定させる
        if (child->kind == ND_STRUCT_DECL) {
            this->resolve_struct_def(child->sval);
        }
        // typedefの宣言: 別名の型に現れる構造体が定義済みか確かめる (typedef名を使っていなくても，未定義の構造体の別名はエラーにする)
        else if (child->kind == ND_TYPEDEF) {
            this->check_struct_exists(child->type, child->loc);
        }
        // グローバル変数宣言: 初期化子を評価し，アドレスを割り当てて登録する
        else if (child->kind == ND_VAR_DECL) {
            if (child->type.is_const) {
                // const変数: 値を確定させて登録する (メモリ番地は割り当てない)
                this->resolve_global_const(child->sval);
            } else if (child->type.base == BASE_STRUCT && child->type.pointer_depth == 0) {
                // 配列でない構造体変数に初期化子を書いた場合はエラーにする (グローバル変数の初期化子は定数式に限り，構造体を写す元は定数式にならないため)
                if (!child->type.is_array && !child->children.empty()) {
                    throw std::string("compiler error: struct variable initializer is not supported for a global variable at ")
                          + loc_to_string(child->children[0]->loc);
                }
                // 構造体変数(配列宣言含む): メンバ構成に基づくアドレス確保のみ行う
                symbol_t *sym = this->register_struct_var(child, LOC_GLOBAL);
                this->symbols_[child->sval] = sym;
                child->sym = sym;
            } else if (is_pointer_value(child->type)) {
                // ポインタ変数: 型に構造体が現れる場合はその定義が済んでいるか確かめ，1ワードを割り当てて登録する
                this->check_struct_exists(child->type, child->loc);
                symbol_t *sym = new symbol_t{child->sval, child->type, LOC_GLOBAL,
                                             this->alloc_var(4, LOC_GLOBAL), true, true};
                this->symbols_[child->sval] = sym;
                child->sym = sym;
                // 初期化子は，全グローバル変数の番地が決まってから検査する (後方で宣言された変数の番地も使えるようにするため)
            } else if (child->type.is_array) {
                // 配列の要素数を確定させる (先に参照されて解決済みなら何もしない)
                this->resolve_decl_type(child);
                // アドレスを割り当てて登録する (確保ワード数は型に応じて計算)
                const int bytes = Analyzer::calc_array_words(child->type) * 4;   // 配列が占めるバイト数
                symbol_t *sym = new symbol_t{child->sval, child->type, LOC_GLOBAL,
                                             this->alloc_var(bytes, LOC_GLOBAL), true, true};
                this->symbols_[child->sval] = sym;
                child->sym = sym;
            } else {
                // スカラー変数: 初期化子があればコンパイル時に計算し，リテラルに置き換える(定数畳み込み)
                if (!child->children.empty()) {
                    const const_value_t init = this->eval_const_expr(child->children[0]);   // 初期化子を計算した値
                    node_t *folded = new node_t;
                    folded->kind = ND_INT_LIT;
                    folded->ival = init.value;
                    folded->type = type_t{BASE_INT, init.is_signed};
                    folded->loc = child->children[0]->loc;
                    // 差し替え前の旧部分木はあえて解放しない
                    // (ASTは全ノードをdeleteせず，コンパイラの終了時にOSがメモリを回収するのに任せる方針のため)
                    child->children[0] = folded;  // 初期化式の子要素を計算済みのリテラルで更新する
                }
                // ソース宣言のグローバル変数はnewでヒープ確保し解放しない (型に関係なく1変数=1ワード(4バイト)使う)
                symbol_t *sym = new symbol_t{child->sval, child->type, LOC_GLOBAL,
                                             this->alloc_var(4, LOC_GLOBAL), true, true};
                this->symbols_[child->sval] = sym;
                child->sym = sym;   // 宣言ノード自身もシンボルを指す (コード生成でアドレス参照に使う)
            }
        }
        // 関数定義: 各引数の名前・型・フレーム上の位置(シンボル)と，関数の引数の型の並び・戻り値型(シグネチャ)を登録する
        // (関数名・戻り値型はグローバル宣言の索引を作る際に登録済み)
        // 各関数本体を検査する際，本体より後ろに定義された関数の呼び出しも引数を検査できるよう，
        // 全関数のシグネチャをここで揃えておく．関数本体の検査は，ここで作った引数の
        // シンボルを，関数本体の名前解決で探す範囲(スコープ)に登録してから本体の文を検査する
        else if (child->kind == ND_FUNC_DEF) {
            // mainの場合 (出力先ごとに決まった形でだけ定義できる．ROMは値を受け渡す呼び出し元が存在しないため戻り値も引数も持たず，
            //  実行ファイルは，Qosmosがプロセスへ渡すコマンド名と引数をmainで受け取り，mainの戻り値を終了状態としてQosmosへ返す)
            if (child->sval == "main") {
                this->check_main_signature(child);
            }
            // 戻り値型に構造体が現れる場合はその定義が済んでいるか確かめる
            this->check_struct_exists(child->type, child->loc);
            auto sig = std::make_shared<func_sig_t>();   // この関数のシグネチャ
            sig->return_type = child->type;
            std::vector<const symbol_t *> params;
            for (size_t i = 0; i + 1 < child->children.size(); i++) {
                node_t *param = child->children[i];
                // 引数の型に構造体が現れる場合はその定義が済んでいるか確かめる
                this->check_struct_exists(param->type, param->loc);

                // 同一関数内での引数名重複はエラー
                for (const symbol_t *p : params) {
                    if (p->name == param->sval) {
                        throw std::string("compiler error: duplicate parameter name '") + source_name(param->sval)
                              + "' at " + loc_to_string(param->loc);
                    }
                }
                // 関数と同名の引数は禁止する (呼び出しの名前f(...)が関数と変数のどちらを指すかを一意にするため)
                if (this->func_names_.count(param->sval)) {
                    throw std::string("compiler error: '") + source_name(param->sval) + "' is already declared as a function at "
                          + loc_to_string(param->loc);
                }
                // 構造体名・列挙型名・列挙子と同名の引数は禁止する
                this->check_not_struct_enum_name(param);
                // ハードウェア変数と同名の引数は禁止する (ハードウェア変数のレジスタの誤上書き防止)
                const auto hw_it = this->symbols_.find(param->sval);
                if (hw_it != this->symbols_.end() && hw_it->second->location == LOC_REGISTER) {
                    throw std::string("compiler error: cannot shadow hardware register '") + source_name(param->sval)
                          + "' at " + loc_to_string(param->loc);
                }

                // 引数はポインタ(番地を保持する)も含め1つにつき1ワードを宣言順に占める
                symbol_t *sym = new symbol_t{param->sval, param->type, LOC_PARAM,
                                             static_cast<int>(params.size()) * 4, true, true};
                param->sym = sym;
                params.push_back(sym);
                sig->param_types.push_back(param->type);
            }
            this->func_params_[child->sval] = params;
            this->func_sigs_[child->sval] = sig;
        }
    }
}

// コンパイル時に値が確定する定数式を計算して値を返す (定数畳み込み)
// 呼び出し元は，配列サイズのように，コンパイル時に値が確定している必要がある文脈
// 実行時の演算と結果が一致するよう，整数昇格と符号の規則に従い，32ビットで折り返して計算する．
// 通常の変数の参照や関数呼び出しなど，コンパイル時に値が確定しない式を含む場合はエラーにする．
// const変数の参照は，その値として計算する．
// また sizeof(変数名) も例外で許可する．sizeofが必要とするのは変数の「値」ではなく「型のサイズ」であり，
// 型は変数の値と無関係にシンボルテーブルから分かるため，変数参照であってもコンパイル時に確定できるため
// (いずれも参照先が後方で宣言されたグローバルの宣言なら，その時点で宣言ノードから型・値を解決する)
// 整数リテラルの符号は，型注釈を終えた式では注釈した型から，終えていない式では値から決める (const変数を置き換えたリテラルは，宣言した型で符号が決まるため)
const_value_t Analyzer::eval_const_expr(const node_t *expr, bool is_annotated) {
    // 整数リテラル
    if (expr->kind == ND_INT_LIT) {
        return {expr->ival, is_annotated ? is_promoted_signed(expr->type) : is_signed_literal(expr->ival)};
    }
    // 文字リテラルはintへ昇格した値
    if (expr->kind == ND_CHAR_LIT) {
        return {expr->ival, true};
    }

    // const変数の参照は値を返す
    if (expr->kind == ND_VAR) {
        const symbol_t *sym = this->lookup_symbol(expr->sval);
        // シンボル表にない場合 (未解決の後方のグローバルのconst変数でありうるため，宣言から解決を試みる)
        if (sym == nullptr) {
            sym = this->resolve_global_const(expr->sval);
        }
        // シンボル表にも宣言にもない名前の場合 (未宣言なのでエラーにする)
        if (sym == nullptr && !this->global_var_decls_.count(expr->sval)) {
            throw std::string("compiler error: use of undeclared identifier '") + source_name(expr->sval)
                  + "' at " + loc_to_string(expr->loc);
        }
        // const変数の場合
        if (sym != nullptr && sym->location == LOC_CONST) {
            return {Analyzer::const_symbol_value(sym), is_promoted_signed(sym->type)};
        }
        // 通常の変数は値がコンパイル時に確定しないので，「定数式でない」エラーとして扱う
    }

    // sizeof: 型名，または変数名の型サイズをコンパイル時に返す (式自体は評価しない．結果はint)
    if (expr->kind == ND_SIZEOF) {
        if (expr->children.empty()) {
            // sizeof(型名)
            return {type_size_bytes(expr->type, this->struct_defs_), true};
        }
        // sizeof(変数名): 値ではなく型だけが必要なのでND_VARのみ許可する
        const node_t *inner = expr->children[0];
        if (inner->kind != ND_VAR) {
            throw std::string("compiler error: sizeof argument in a constant expression "
                               "must be a type name or variable name at ")
                  + loc_to_string(inner->loc);
        }
        const symbol_t *sym = this->lookup_symbol(inner->sval);
        // シンボル表に登録済みの変数の場合
        if (sym != nullptr) {
            return {type_size_bytes(sym->type, this->struct_defs_), true};
        }
        // まだ登録されていないグローバルの宣言は，宣言ノードから型を確定させてサイズを求める
        const auto it = this->global_var_decls_.find(inner->sval);
        // グローバルの宣言もない場合
        if (it == this->global_var_decls_.end()) {
            throw std::string("compiler error: use of undeclared identifier '") + source_name(inner->sval)
                  + "' at " + loc_to_string(inner->loc);
        }
        this->resolve_decl_type(it->second);
        return {type_size_bytes(it->second->type, this->struct_defs_), true};
    }

    // 前置単項演算
    if (expr->kind == ND_UNOP) {
        const const_value_t v = this->eval_const_expr(expr->children[0], is_annotated);
        // -・+・~ の結果はオペランドの昇格後の型，! の結果はint
        if      (expr->sval == "-") return {wrap32(-v.value, v.is_signed), v.is_signed};
        else if (expr->sval == "+") return v;
        else if (expr->sval == "~") return {wrap32(~v.value, v.is_signed), v.is_signed};
        else if (expr->sval == "!") return {(v.value == 0) ? 1 : 0, true};
        // ++/-- は変数にしか使えないので定数式では不可 (下のエラーに落ちる)
    }

    // 整数へのキャスト (ポインタへのキャストは値が番地になるため下のエラーに落ち，
    // ポインタから整数へのキャストは変換する式の計算がエラーになる)
    if (expr->kind == ND_CAST && !is_pointer_value(expr->type)) {
        const const_value_t v = this->eval_const_expr(expr->children[0], is_annotated);
        // 定数式の値は整数昇格後のint/unsigned intとして持つため，結果の符号はキャストした型を整数昇格した型に従う
        // ((unsigned char)-1は，値255のintになる)
        return {convert_integer(v.value, expr->type), is_promoted_signed(expr->type)};
    }

    // 二項演算
    if (expr->kind == ND_BINOP) {
        const const_value_t l = this->eval_const_expr(expr->children[0], is_annotated);
        const const_value_t r = this->eval_const_expr(expr->children[1], is_annotated);
        return Analyzer::eval_const_binop(expr, l, r);
    }

    // 三項演算: 結果の型は両分岐の値の型から決まるため，選ばれない分岐も計算する
    if (expr->kind == ND_TERNARY) {
        const const_value_t cond = this->eval_const_expr(expr->children[0], is_annotated);
        const const_value_t then_value = this->eval_const_expr(expr->children[1], is_annotated);
        const const_value_t else_value = this->eval_const_expr(expr->children[2], is_annotated);
        const bool is_signed = then_value.is_signed && else_value.is_signed;                // 結果が符号付きか
        const long long chosen = (cond.value != 0) ? then_value.value : else_value.value;   // 選ばれた分岐の値
        return {wrap32(chosen, is_signed), is_signed};
    }

    // 通常の変数参照・関数呼び出し等はコンパイル時に値が確定しないのでエラー
    throw std::string("compiler error: expression must be a constant expression at ")
          + loc_to_string(expr->loc);
}

// 二項演算の定数式を，実行時の演算と同じ規則で計算する
// 符号なしの演算では，両辺を符号なし32ビットの値として解釈し直してから計算する
const_value_t Analyzer::eval_const_binop(const node_t *expr, const const_value_t &l, const const_value_t &r) {
    const std::string &op = expr->sval;   // 演算子
    const bool is_signed = is_signed_operation_by_signs(op, l.is_signed, r.is_signed);   // 符号付きで演算するか
    const long long lv = wrap32(l.value, is_signed);   // 演算の符号で解釈した左辺
    const long long rv = wrap32(r.value, is_signed);   // 演算の符号で解釈した右辺

    // 論理演算・比較の結果は0/1のint
    if (op == "&&") return {(lv != 0 && rv != 0) ? 1 : 0, true};
    if (op == "||") return {(lv != 0 || rv != 0) ? 1 : 0, true};
    if (op == "==") return {(lv == rv) ? 1 : 0, true};
    if (op == "!=") return {(lv != rv) ? 1 : 0, true};
    if (op == "<")  return {(lv < rv) ? 1 : 0, true};
    if (op == ">")  return {(lv > rv) ? 1 : 0, true};
    if (op == "<=") return {(lv <= rv) ? 1 : 0, true};
    if (op == ">=") return {(lv >= rv) ? 1 : 0, true};

    // 除算・剰余: 実行時にCPUが停止する，または結果が定まらない組み合わせはコンパイル時に検出する
    if (op == "/" || op == "%") {
        // ゼロ除算の場合
        if (rv == 0) {
            throw std::string("compiler error: division by zero at ") + loc_to_string(expr->loc);
        }
        // 符号付きの最小値を-1で割る場合 (商が32ビットで表せない)
        if (is_signed && lv == -2147483648LL && rv == -1) {
            throw std::string("compiler error: division overflow at ") + loc_to_string(expr->loc);
        }
    }

    // 乗算・左シフトは64ビットの符号付き整数でも桁あふれしうるため，符号なし64ビットで計算して下位32ビットを得る
    const unsigned long long ulv = static_cast<unsigned long long>(lv);   // 符号なし64ビットで扱う左辺
    const unsigned long long urv = static_cast<unsigned long long>(rv);   // 符号なし64ビットで扱う右辺
    long long result;   // 32ビットで折り返す前の結果
    if      (op == "+")  result = lv + rv;
    else if (op == "-")  result = lv - rv;
    else if (op == "*")  result = static_cast<long long>((ulv * urv) & 0xFFFFFFFFULL);
    else if (op == "/")  result = lv / rv;
    else if (op == "%")  result = lv % rv;
    else if (op == "&")  result = lv & rv;
    else if (op == "|")  result = lv | rv;
    else if (op == "^")  result = lv ^ rv;
    // シフトは，CPUのシフト命令と同じ結果になるよう，シフト量が32以上かどうかで結果の求め方を分ける
    else if (op == "<<" || op == ">>") {
        const unsigned long long amount = urv & 0xFFFFFFFFULL;   // シフト量(右辺の32ビットのビット列を符号なし整数とみなした値．負の値も32以上になる)
        // 32以上なら全ビットがあふれ，左シフトは0，右シフトは左辺の符号ビットで埋めた値になる(符号なしの左辺は負にならないため0になる)．
        // C++のシフト演算子へ渡さないのは，64以上で未定義動作になるため
        if (amount >= 32)    result = (op == ">>" && lv < 0) ? -1 : 0;
        // 左シフトは，桁あふれした上位ビットを捨てる
        else if (op == "<<") result = static_cast<long long>((ulv << amount) & 0xFFFFFFFFULL);
        // 右シフトは，左辺が符号付きなら算術，符号なしなら論理になる
        else                 result = lv >> amount;
    }
    else {
        throw std::string("compiler error: expression must be a constant expression at ")
              + loc_to_string(expr->loc);
    }
    return {wrap32(result, is_signed), is_signed};
}

// 配列が占有するワード数を計算する
// (1要素のバイト数はint・ポインタが4，shortが2，charが1．要素を詰めて並べ，ワード単位に切り上げる)
int Analyzer::calc_array_words(const type_t &type) {
    const int n = type.array_size;
    // ポインタの配列の場合 (要素は番地を保持する1ワード)
    if (type.pointer_depth > 0) return n;
    switch (type.base) {
        case BASE_INT:   return n;             // 32ビット: 1要素=1ワード
        case BASE_SHORT: return (n + 1) / 2;   // 16ビット: 2要素=1ワード
        case BASE_CHAR:  return (n + 3) / 4;   // 8ビット: 4要素=1ワード
        default:
            throw std::string("compiler error: unsupported array element type");
    }
}

// 型の論理バイト数を返す (sizeof・ポインタ演算の単位用．C言語準拠で実メモリのワード境界は考慮しない)
// 配列は「要素数 × 要素型のバイト数」を返す．構造体はメンバの合計ワード数から求める(構造体定義の参照が必要)
int type_size_bytes(const type_t &type, const std::map<std::string, struct_def_t> &struct_defs) {
    // ポインタとその配列の場合 (指す先の型によらず，要素は番地を保持する4バイト．構造体型より先に判定する)
    if (type.pointer_depth > 0) {
        return type.is_array ? 4 * type.array_size : 4;
    }
    if (type.base == BASE_STRUCT) {
        // BASE_STRUCT型の型情報はresolve_decl_typeが構造体の存在を検証して定義を解決した後にしか
        // 使われないため(未定義の構造体はそこで既にコンパイルエラーになる)，ここに渡ってくる
        // typeのstruct_nameは常に登録済みであり，探索に失敗することはない．
        // 構造体配列は「構造体1個分のバイト数×要素数」を返す
        const int struct_bytes = struct_defs.at(type.struct_name).total_words * 4;
        return type.is_array ? struct_bytes * type.array_size : struct_bytes;
    }
    int elem_bytes;
    switch (type.base) {
        case BASE_CHAR:  elem_bytes = 1; break;
        case BASE_SHORT: elem_bytes = 2; break;
        case BASE_INT:   elem_bytes = 4; break;
        default:
            throw std::string("compiler error: sizeof of unsupported type");
    }
    return type.is_array ? elem_bytes * type.array_size : elem_bytes;
}

// 型に構造体名が現れる場合，その構造体が定義済みであることを確かめる (現れなければ何もしない)
// ポインタの指す先の構造体は宣言時に定義を解決しないため，名前が存在することだけをここで確かめる
void Analyzer::check_struct_exists(const type_t &type, const loc_t &loc) const {
    // 構造体型(構造体へのポインタを含む)で，その構造体が定義されていない場合
    if (type.base == BASE_STRUCT && this->struct_decl_nodes_.count(type.struct_name) == 0) {
        throw std::string("compiler error: use of undeclared struct '") + type.struct_name
              + "' at " + loc_to_string(loc);
    }
    // 関数ポインタの場合 (戻り値型・引数型にも構造体へのポインタが現れうる)
    if (type.base == BASE_FUNC) {
        this->check_struct_exists(type.func_sig->return_type, loc);
        for (const type_t &param_type : type.func_sig->param_types) {
            this->check_struct_exists(param_type, loc);
        }
    }
}

// mainの定義が出力先で許す形であることを確かめる
// 型は表記で比べる (引数にはconstを付けられないため，表記が一致すれば型も一致する)
void Analyzer::check_main_signature(const node_t *func) const {
    std::string signature = type_to_string(func->type) + " main(";   // 引数の名前を除いた定義の形
    // 最後の子は関数本体ブロックのため，それより前の子を引数として並べる (引数が無ければ(void)と書く)
    if (func->children.size() == 1) signature += "void";
    for (size_t i = 0; i + 1 < func->children.size(); i++) {
        if (i > 0) signature += ", ";
        signature += type_to_string(func->children[i]->type);
    }
    signature += ")";

    // 実行ファイルの場合 (Qosmosがプロセスへ引数を渡すため，引数を使わない形と受け取る形のどちらかにする)
    if (this->is_bin_mode_) {
        if (signature != "int main(void)" && signature != "int main(int, char **)") {
            throw std::string("compiler error: 'main' must be 'int main(void)' or 'int main(int, char **)' at ")
                  + loc_to_string(func->loc);
        }
    }
    // ROMの場合 (リセット後に実行が始まり，値を受け渡す呼び出し元が存在しないため)
    else if (signature != "void main(void)") {
        throw std::string("compiler error: 'main' must be 'void main(void)' at ") + loc_to_string(func->loc);
    }
}

// ポインタ型のグローバル変数の初期化子を検査する
// グローバル変数の初期化子は，mainより前に実行される処理が存在しないため，コンパイル時に値が決まる式に限る．
// ポインタの場合は整数の定数式の代わりに，グローバル変数・関数の番地(に整数定数を足し引きした式)とnullptr，
// およびそれらや整数定数をポインタへキャストした式を許す．
// 値は整数のように畳み込まず，他の初期化子と同じくmainの先頭で番地を求めて書き込む
void Analyzer::check_global_pointer_inits() {
    for (node_t *decl : this->root_->children) {
        // 変数宣言でない・ポインタ型でない・初期化子を持たない，のいずれかに当てはまる場合は検査しない
        if (decl->kind != ND_VAR_DECL || !is_pointer_value(decl->type) || decl->children.empty()) continue;
        node_t *init = decl->children[0];   // 初期化子の式
        // 初期化子を値として検査し，名前解決と型注釈を行う
        this->analyze_value(init);
        // 初期化子の値を変数の型の格納先へ格納できるか検査する (整数の値・指す先の型が異なるポインタはエラー)
        Analyzer::check_assignable(decl->type, init, "initialization");
        // コンパイル時に番地が決まらない式の場合 (変数の値の参照・関数呼び出し・間接参照等)
        if (!Analyzer::is_address_constant(init)) {
            throw std::string("compiler error: initializer of global pointer '") + source_name(decl->sval)
                  + "' must be nullptr, an address of a global variable or function, "
                    "or an integer constant cast to a pointer at "
                  + loc_to_string(init->loc);
        }
    }
}

// コンパイル時に値が決まる番地の式かを返す
// (nullptr・関数の番地・グローバル配列や文字列リテラルの先頭・&グローバルの左辺値と，それらに整数定数を足し引きした式，
//  およびそれらや整数定数をポインタへキャストした式)
bool Analyzer::is_address_constant(const node_t *expr) {
    switch (expr->kind) {
        // nullptr・関数の番地・文字列リテラルの先頭の番地の場合 (常にコンパイル時に決まる)
        case ND_NULLPTR:
        case ND_FUNC_ADDR:
        case ND_STRING_LIT:
            return true;
        // 配列の先頭の番地として使われる変数 (グローバルスコープにはグローバル変数しかない)
        case ND_VAR:
            return expr->is_decayed;
        // メンバ配列の先頭の番地として使われるメンバ
        case ND_MEMBER_ACCESS:
            return expr->is_decayed && Analyzer::is_static_lvalue(expr);
        // &の場合 (対象の番地がコンパイル時に決まる左辺値ならよい)
        case ND_ADDR_OF:
            return Analyzer::is_static_lvalue(expr->children[0]);
        // ポインタへのキャストの場合 (変換する式が整数定数か，コンパイル時に決まる番地ならよい)
        case ND_CAST: {
            const node_t *operand = expr->children[0];   // 変換する式
            return is_pointer_value(expr->type)
                && (Analyzer::is_integer_constant(operand) || Analyzer::is_address_constant(operand));
        }
        // ポインタに整数定数を足し引きした式の場合
        case ND_BINOP: {
            const node_t *lhs = expr->children[0];   // 左辺
            const node_t *rhs = expr->children[1];   // 右辺
            // 整数定数+ポインタの場合 (ポインタ側の番地がコンパイル時に決まればよい)
            if (expr->sval == "+" && Analyzer::is_integer_constant(lhs)) {
                return Analyzer::is_address_constant(rhs);
            }
            // ポインタ±整数定数の場合 (ポインタ側の番地がコンパイル時に決まり，整数側が整数定数ならよい)
            return (expr->sval == "+" || expr->sval == "-")
                && Analyzer::is_address_constant(lhs) && Analyzer::is_integer_constant(rhs);
        }
        // それ以外(変数の値の参照・関数呼び出し・間接参照等)の場合 (実行時に値が決まる)
        default:
            return false;
    }
}

// 番地がコンパイル時に決まる左辺値かを返す
// (グローバル変数と，その配列要素(添字が整数定数)・メンバ．グローバルスコープにはグローバル変数しかない)
bool Analyzer::is_static_lvalue(const node_t *expr) {
    switch (expr->kind) {
        // 変数の場合 (グローバルスコープで名前解決した変数はグローバル変数であり，番地が固定)
        case ND_VAR:
            return true;
        // 配列の要素の場合 (ポインタの指す先は実行時に決まるため，配列そのものの要素に限る)
        case ND_ARRAY_ACCESS: {
            const bool has_const_index = Analyzer::is_integer_constant(expr->children[0]);   // 添字が整数定数か
            // 配列変数の要素の場合
            if (expr->children.size() == 1) {
                return has_const_index && expr->sym->type.is_array;
            }
            // メンバ配列の要素の場合
            const node_t *base = expr->children[1];   // 添字を付ける基底の式
            return has_const_index && base->kind == ND_MEMBER_ACCESS && base->type.is_array
                && Analyzer::is_static_lvalue(base);
        }
        // 構造体のメンバの場合 (構造体変数か，構造体配列の要素のメンバに限る)
        case ND_MEMBER_ACCESS: {
            const node_t *base = expr->children[0];   // メンバが属する構造体の式
            return base->kind == ND_VAR
                || (base->kind == ND_ARRAY_ACCESS && Analyzer::is_static_lvalue(base));
        }
        // それ以外(ポインタの指す先等)の場合 (番地が実行時に決まる)
        default:
            return false;
    }
}

// 値がコンパイル時に決まる整数の式かを返す
// const変数は名前解決の時点で値のリテラルに置き換わっているため，リテラルと演算子だけを調べればよい
bool Analyzer::is_integer_constant(const node_t *expr) {
    switch (expr->kind) {
        // リテラル・sizeofの場合 (値が決まっている)
        case ND_INT_LIT:
        case ND_CHAR_LIT:
        case ND_SIZEOF:
            return true;
        // 単項演算 (++/--は変数を書き換えるため除く)
        case ND_UNOP:
            return expr->sval != "++" && expr->sval != "--" && Analyzer::is_integer_constant(expr->children[0]);
        // 二項演算・三項演算子の場合 (オペランドがすべて整数定数ならよい)
        case ND_BINOP:
            return Analyzer::is_integer_constant(expr->children[0]) && Analyzer::is_integer_constant(expr->children[1]);
        case ND_TERNARY:
            return Analyzer::is_integer_constant(expr->children[0]) && Analyzer::is_integer_constant(expr->children[1])
                && Analyzer::is_integer_constant(expr->children[2]);
        // 整数へのキャストの場合 (変換する式が整数定数ならよい)
        case ND_CAST:
            return !is_pointer_value(expr->type) && Analyzer::is_integer_constant(expr->children[0]);
        // それ以外(変数の値の参照・関数呼び出し等)の場合 (実行時に値が決まる)
        default:
            return false;
    }
}

// 5パス目: 各関数本体を検査する
// ND_FUNC_DEFのchildren = [param0, param1, ..., block] (引数がなければchildren[0]がブロック)
void Analyzer::analyze_functions() {
    for (node_t *child : this->root_->children) {
        if (child->kind != ND_FUNC_DEF) continue;

        // 現在解析中の関数名・戻り値型を記録する (呼び出しグラフ構築・return文の整合性検査用)
        this->current_function_ = child->sval;
        this->current_return_type_ = child->type;
        this->call_graph_[child->sval];   // 呼び出し先が無い関数もグラフに登録しておく(空集合)
        // ローカル変数はこの関数のフレーム内に確保するため，関数ごとにオフセットを0から数え直す
        this->local_size_ = 0;

        // 関数スコープを開く (引数と本体の直下のローカル変数が同じスコープに入る)
        this->scopes_.push_back({});

        // 引数をスコープに登録する (シンボル自体はグローバル変数の登録と同じパスで作成済み)
        for (const symbol_t *sym : this->func_params_[child->sval]) {
            this->scopes_.back()[sym->name] = sym;
        }

        // 関数本体ブロック(最後の子)の文を，関数スコープの中で検査する
        // (本体のスコープを積まないことで，引数と同じ名前のローカル変数を本体の直下に宣言すると二重宣言になる)
        for (node_t *stmt : child->children.back()->children) {
            this->analyze_stmt(stmt);
        }

        // 確定したローカル変数領域の大きさを記録する (コード生成がフレームの大きさを決めるのに使う)
        this->func_local_sizes_[child->sval] = this->local_size_;

        // 関数スコープを閉じる
        this->scopes_.pop_back();
    }
}

// ブロックを検査する (新しいローカルスコープを積み，抜けるときに捨てる)
void Analyzer::analyze_block(node_t *block) {
    this->scopes_.push_back({});   // 新しいスコープを積む
    for (node_t *stmt : block->children) {
        this->analyze_stmt(stmt);
    }
    this->scopes_.pop_back();      // スコープを捨てる
}

// 文を検査する
void Analyzer::analyze_stmt(node_t *stmt) {
    // 変数宣言
    if (stmt->kind == ND_VAR_DECL) {
        this->analyze_local_decl(stmt);
    }
    // ブロック (入れ子の { ... })
    else if (stmt->kind == ND_BLOCK) {
        this->analyze_block(stmt);
    }
    // return文: 関数の戻り値型とreturn文の有無・値が一致するか検査する
    else if (stmt->kind == ND_RETURN) {
        if (stmt->children.empty()) {
            // void関数はreturn文自体が任意なので，値なしのreturn;はvoid以外のときのみエラー
            if (this->current_return_type_.base != BASE_VOID) {
                throw std::string("compiler error: non-void function '") + source_name(this->current_function_)
                      + "' must return a value at " + loc_to_string(stmt->loc);
            }
        } else {
            if (this->current_return_type_.base == BASE_VOID) {
                throw std::string("compiler error: void function '") + source_name(this->current_function_)
                      + "' cannot return a value at " + loc_to_string(stmt->loc);
            }
            this->analyze_value(stmt->children[0]);
            // 戻り値を戻り値型の格納先へ格納できるか検査する (ポインタと整数の取り違え・指す先の型の違いをエラーにする．
            // 整数どうしは幅への切り詰めも行わずそのまま返す)
            Analyzer::check_assignable(this->current_return_type_, stmt->children[0], "return");
        }
    }
    // if文 (children: 条件, then節, [else節])
    else if (stmt->kind == ND_IF) {
        this->analyze_value(stmt->children[0]);    // 条件
        this->analyze_stmt(stmt->children[1]);     // then節
        if (stmt->children.size() == 3) {
            this->analyze_stmt(stmt->children[2]); // else節
        }
    }
    // while文 (children: 条件, 本体)
    else if (stmt->kind == ND_WHILE) {
        this->analyze_value(stmt->children[0]);    // 条件
        this->loop_depth_++;
        this->analyze_stmt(stmt->children[1]);     // 本体
        this->loop_depth_--;
    }
    // for文 (children: 初期化, 条件, 更新, 本体．省略された部分はnullptr)
    else if (stmt->kind == ND_FOR) {
        // for全体で1つのスコープを張る (初期化部で宣言した変数を条件・更新・本体から見えるようにする)
        this->scopes_.push_back({});
        if (stmt->children[0]) this->analyze_stmt(stmt->children[0]);  // 初期化
        if (stmt->children[1]) this->analyze_value(stmt->children[1]); // 条件
        if (stmt->children[2]) this->analyze_discarded(stmt->children[2]);  // 更新
        this->loop_depth_++;
        this->analyze_stmt(stmt->children[3]);                         // 本体
        this->loop_depth_--;
        this->scopes_.pop_back();
    }
    // do-while文 (children: 本体, 条件)
    else if (stmt->kind == ND_DO_WHILE) {
        this->loop_depth_++;
        this->analyze_stmt(stmt->children[0]);     // 本体
        this->loop_depth_--;
        this->analyze_value(stmt->children[1]);    // 条件
    }
    // switch文
    else if (stmt->kind == ND_SWITCH) {
        this->analyze_switch(stmt);
    }
    // break文 (ループまたはswitchの中でのみ許される)
    else if (stmt->kind == ND_BREAK) {
        if (this->loop_depth_ == 0 && this->switch_depth_ == 0) {
            throw std::string("compiler error: 'break' outside loop or switch at ")
                  + loc_to_string(stmt->loc);
        }
    }
    // continue文 (ループの中でのみ許される)
    else if (stmt->kind == ND_CONTINUE) {
        if (this->loop_depth_ == 0) {
            throw std::string("compiler error: 'continue' outside loop at ")
                  + loc_to_string(stmt->loc);
        }
    }
    // asm文
    else if (stmt->kind == ND_ASM) {
        this->analyze_asm(stmt);
    }
    // それ以外は式文として検査する (求まった値は使わない)
    else {
        this->analyze_discarded(stmt);
    }
}

// asm文の入力の値を求められない場合のエラーメッセージを返す
static std::string asm_input_error(const loc_t &loc) {
    return std::string("compiler error: asm input must be an integer constant expression, an address of a global variable or a function name at ")
           + loc_to_string(loc);
}

// asm文を検査し，関数名以外の入力について，雛形へ埋め込む値を入力の式に書き込む
// 入力の式を名前解決・型注釈してから，入力の種類ごとに次のとおり扱う
// - 関数名: 関数ラベルの名前で置き換えるため，値を求めない
// - ポインタの値の式: グローバル変数の番地として値を求める
// - 整数の式: 定数式として値を求める
void Analyzer::analyze_asm(node_t *stmt) {
    for (node_t *input : stmt->children) {
        // 入力の式を名前解決・型注釈する
        this->analyze_value(input);

        // 関数名の場合
        if (input->kind == ND_FUNC_ADDR) {
            // asm文を書いた関数から呼ばれうる関数として，呼び出しグラフに加える (スタックの量の見積もりに含めるため)
            this->call_graph_[this->current_function_].insert(input->sval);
            continue;
        }

        // ポインタの値の式の場合
        if (is_pointer_value(input->type)) {
            // グローバル変数の番地を，雛形へ埋め込む値として書き込む
            input->ival = this->eval_global_address(input, input->loc);
            continue;
        }

        // 整数の定数式でない場合 (変数の値など，実行時に値が決まる)
        if (!Analyzer::is_integer_constant(input)) {
            throw asm_input_error(input->loc);
        }
        // 定数式の値を，雛形へ埋め込む値として書き込む
        input->ival = this->eval_const_expr(input, true).value;
    }
}

// グローバル変数の番地を表す式の番地を求める
long long Analyzer::eval_global_address(const node_t *expr, const loc_t &loc) {
    switch (expr->kind) {
        // 配列の先頭の番地として使われる変数・メンバ配列の場合
        case ND_VAR:
        case ND_MEMBER_ACCESS:
            // 配列の先頭の番地として使われている場合は，その配列の番地を返す
            if (expr->is_decayed) return this->eval_global_lvalue_address(expr, loc);
            break;

        // &の場合
        case ND_ADDR_OF:
            // &を付けた変数・要素・メンバの番地を返す
            return this->eval_global_lvalue_address(expr->children[0], loc);

        // 番地に整数定数を足し引きした式の場合 (整数に，指す先1個分のバイト数を掛けて足し引きする)
        case ND_BINOP: {
            const node_t *lhs = expr->children[0];   // 左辺
            const node_t *rhs = expr->children[1];   // 右辺

            // 整数定数+番地の場合
            if (
                // 足し算である
                expr->sval == "+"
                // かつ，左辺が整数定数である
                && Analyzer::is_integer_constant(lhs)
                // かつ，右辺が番地である
                && is_pointer_value(rhs->type)) {
                const long long bytes = type_size_bytes(pointee_type(rhs->type), this->struct_defs_);   // 指す先1個分のバイト数
                // 右辺の番地に，整数の分のバイト数を足して返す
                return this->eval_const_expr(lhs, true).value * bytes + this->eval_global_address(rhs, loc);
            }

            // 番地±整数定数の場合 (ポインタどうしの差は，右辺が整数定数でないため当たらない)
            if (
                // 左辺が番地である
                is_pointer_value(lhs->type)
                // かつ，右辺が整数定数である
                && Analyzer::is_integer_constant(rhs)) {
                const long long bytes = type_size_bytes(pointee_type(lhs->type), this->struct_defs_);   // 指す先1個分のバイト数
                const long long offset = this->eval_const_expr(rhs, true).value * bytes;                 // 足し引きするバイト数
                // 左辺の番地に，バイト数を足し引きして返す
                return this->eval_global_address(lhs, loc) + (expr->sval == "+" ? offset : -offset);
            }
            break;
        }

        default:
            break;
    }

    // それ以外の式はエラーにする (番地をコンパイル時に求められる式は，ここまでの形に限るため)
    throw asm_input_error(loc);
}

// グローバル変数と，その定数の添字の要素・メンバの番地を求める
long long Analyzer::eval_global_lvalue_address(const node_t *expr, const loc_t &loc) {
    switch (expr->kind) {
        // 変数の場合
        case ND_VAR:
            // グローバル変数なら，その番地を返す
            if (expr->sym->location == LOC_GLOBAL) return expr->sym->address;
            break;

        // 配列の要素の場合 (ポインタの指す先は実行時に決まるため，配列そのものの要素に限る)
        case ND_ARRAY_ACCESS: {
            const node_t *index = expr->children[0];   // 添字
            // 添字が実行時に決まる場合は，エラーにする
            if (!Analyzer::is_integer_constant(index)) break;
            const long long offset = this->eval_const_expr(index, true).value * type_size_bytes(expr->type, this->struct_defs_);   // 先頭からのバイト数

            // 配列変数の要素の場合
            if (expr->children.size() == 1) {
                // グローバルの配列の要素の場合
                if (
                    // 配列である (ポインタでない)
                    expr->sym->type.is_array
                    // かつ，グローバル変数である
                    && expr->sym->location == LOC_GLOBAL) {
                    // 配列の番地に，先頭からのバイト数を足して返す
                    return expr->sym->address + offset;
                }
                break;
            }

            const node_t *base = expr->children[1];   // 添字を付ける基底の式
            // メンバ配列の要素の場合
            if (
                // 基底がメンバである
                base->kind == ND_MEMBER_ACCESS
                // かつ，そのメンバが配列である (ポインタでない)
                && base->type.is_array) {
                // メンバ配列の番地に，先頭からのバイト数を足して返す
                return this->eval_global_lvalue_address(base, loc) + offset;
            }
            break;
        }

        // 構造体のメンバの場合
        case ND_MEMBER_ACCESS: {
            const node_t *base = expr->children[0];   // メンバが属する構造体の式

            // 構造体変数のメンバの場合 (名前解決が，メンバの番地を持つシンボルを合成している)
            if (base->kind == ND_VAR) {
                // グローバル変数のメンバなら，その番地を返す
                if (expr->sym->location == LOC_GLOBAL) return expr->sym->address;
                break;
            }

            // 構造体配列の要素のメンバの場合 (配列の番地 + 添字 × 構造体1個分のバイト数 + メンバの位置)
            if (base->kind == ND_ARRAY_ACCESS && base->children.size() == 1) {
                const symbol_t *array = base->sym;          // 構造体配列のシンボル
                const node_t *index = base->children[0];    // 添字
                // 番地をコンパイル時に求められない場合
                if (
                    // 構造体へのポインタである
                    !array->type.is_array
                    // または，ローカル変数である
                    || array->location != LOC_GLOBAL
                    // または，添字が整数定数でない
                    || !Analyzer::is_integer_constant(index)) {
                    break;
                }
                const long long stride = this->struct_defs_.at(array->type.struct_name).total_words * 4;              // 構造体1個分のバイト数
                const long long member_offset = this->find_member(array->type.struct_name, expr).offset_words * 4;   // メンバの位置
                // 要素の番地に，メンバの位置を足して返す
                return array->address + this->eval_const_expr(index, true).value * stride + member_offset;
            }
            break;
        }

        default:
            break;
    }

    // それ以外の式はエラーにする (番地をコンパイル時に求められる式は，ここまでの形に限るため)
    throw asm_input_error(loc);
}

// switch文を検査する (children: 条件式, 本体の文とcase/defaultラベルが平坦に並ぶ)
void Analyzer::analyze_switch(node_t *stmt) {
    this->analyze_value(stmt->children[0]);   // 条件式
    // 条件式がポインタの場合 (case値は整数定数であり，番地と比べる意味がないためエラーにする)
    if (is_pointer_like(stmt->children[0]->type)) {
        throw std::string("compiler error: switch condition must be an integer at ")
              + loc_to_string(stmt->children[0]->loc);
    }

    this->switch_depth_++;            // switchの中ではbreakが許される
    this->scopes_.push_back({});      // switch本体のスコープ

    std::set<long long> case_values;  // case値の32ビットのビット列 (重複検出用)
    bool has_default = false;         // defaultの重複検出用

    // 本体(children[1..])を順に検査する
    for (size_t i = 1; i < stmt->children.size(); i++) {
        node_t *child = stmt->children[i];
        // case節: 値は定数式．畳み込んで重複チェックし，結果をivalに保存する
        if (child->kind == ND_CASE) {
            const long long v = this->eval_const_expr(child->children[0]).value;
            // 条件の値とはビット列の一致で比較するため，ビット列が同じcase値を重複とみなす(-1と0xFFFFFFFF等)
            const long long bits = v & 0xFFFFFFFFLL;   // case値の32ビットのビット列
            if (case_values.count(bits)) {
                throw std::string("compiler error: duplicate case value at ")
                      + loc_to_string(child->loc);
            }
            case_values.insert(bits);
            child->ival = v;   // コード生成器が参照できるよう畳み込み結果を保存する
        }
        // default節: 重複は不可
        else if (child->kind == ND_DEFAULT) {
            if (has_default) {
                throw std::string("compiler error: multiple default labels at ")
                      + loc_to_string(child->loc);
            }
            has_default = true;
        }
        // それ以外は通常の文として検査する
        else {
            this->analyze_stmt(child);
        }
    }

    this->scopes_.pop_back();
    this->switch_depth_--;
}

// ローカル変数宣言を検査し，現在のスコープに登録する
void Analyzer::analyze_local_decl(node_t *decl) {
    // 同一スコープ内での二重宣言はエラー (外側のスコープの変数・引数・グローバル変数と同じ名前は，シャドーイングとして許容する)
    if (this->scopes_.back().count(decl->sval)) {
        throw std::string("compiler error: redefinition of '") + source_name(decl->sval)
              + "' at " + loc_to_string(decl->loc);
    }

    // 関数と同名のローカル変数は宣言できない (呼び出しの名前f(...)が関数と変数のどちらを指すかを一意にするため)
    if (this->func_names_.count(decl->sval)) {
        throw std::string("compiler error: '") + source_name(decl->sval) + "' is already declared as a function at "
              + loc_to_string(decl->loc);
    }
    // 構造体名・列挙型名・列挙子と同名のローカル変数は宣言できない
    this->check_not_struct_enum_name(decl);
    // ハードウェア変数と同名のローカル変数は宣言できない (ハードウェア変数のレジスタを上書きしないように禁止する)
    const symbol_t *shadowed = this->lookup_symbol(decl->sval);
    if (shadowed != nullptr && shadowed->location == LOC_REGISTER) {
        throw std::string("compiler error: cannot redeclare hardware register '") + source_name(decl->sval)
              + "' at " + loc_to_string(decl->loc);
    }

    if (decl->type.is_const) {
        // const変数: 初期化子を定数式として計算して値を持たせる (メモリ番地は割り当てない)
        // 登録より前に計算するため，初期化子中の同名の参照は外側のスコープの変数を指す
        symbol_t *sym = this->register_const_var(decl);
        this->scopes_.back()[decl->sval] = sym;
        decl->sym = sym;
    } else if (decl->type.base == BASE_STRUCT && decl->type.pointer_depth == 0) {
        // 構造体変数(配列宣言含む): 構造体が定義済みか確かめる
        this->check_struct_exists(decl->type, decl->loc);
        // 配列でない構造体変数で初期化子がある場合は，写す元として先に検査する
        // (登録より前に行い，自己参照 struct Tag v = v; では外側のvを参照させる．配列の子は要素数の式)
        if (!decl->type.is_array && !decl->children.empty()) {
            this->analyze_struct_source(decl->children[0], decl->type, "initialization");
        }
        // メンバ構成に基づいてアドレスを確保し，登録する
        symbol_t *sym = this->register_struct_var(decl, LOC_LOCAL);
        this->scopes_.back()[decl->sval] = sym;
        decl->sym = sym;
    } else if (decl->type.is_array) {
        // 配列の要素数を確定させる (文字列リテラルの長さ，または定数式)
        this->resolve_decl_type(decl);
        // フレーム内のオフセットを割り当てて登録する
        const int bytes = Analyzer::calc_array_words(decl->type) * 4;   // 配列が占めるバイト数
        symbol_t *sym = new symbol_t{decl->sval, decl->type, LOC_LOCAL,
                                     this->alloc_var(bytes, LOC_LOCAL), true, true};
        this->scopes_.back()[decl->sval] = sym;
        decl->sym = sym;
    } else {
        // スカラー変数(ポインタを含む): 指す先の構造体が定義済みか確かめる
        this->check_struct_exists(decl->type, decl->loc);
        // 初期化式があれば先に検査する (登録より前に行い，自己参照 int x = x; では外側のxを参照させる)
        if (!decl->children.empty()) {
            // 初期化子を値として検査し，名前解決と型注釈を行う
            this->analyze_value(decl->children[0]);
            // 初期化子の値を変数の型の格納先へ格納できるか検査する (ポインタと整数の取り違え・指す先の型の違いをエラーにする)
            Analyzer::check_assignable(decl->type, decl->children[0], "initialization");
        }
        // フレーム内のオフセットを割り当てて登録する (型に関係なく1変数=1ワード(4バイト)使う)
        symbol_t *sym = new symbol_t{decl->sval, decl->type, LOC_LOCAL,
                                     this->alloc_var(4, LOC_LOCAL), true, true};
        this->scopes_.back()[decl->sval] = sym;
        decl->sym = sym;   // 宣言ノード自身もシンボルを指す
    }
}

// 組み込み関数(streq/strcopy)の引数をチェックする
// 引数は配列のまま検査する(先頭要素へのポインタとして扱うと，打ち切りに使う宣言サイズが分からなくなるため)
void Analyzer::check_char_array_operand(node_t *target, const std::string &builtin_name) {
    this->analyze_expr(target);
    // ポインタの場合 (指す先の配列の大きさが分からず，打ち切りの判定ができないため)
    if (is_pointer_like(target->type)) {
        throw std::string("compiler error: ") + builtin_name
              + " does not support pointers (the array size is unknown) at " + loc_to_string(target->loc);
    }
    // char型の配列でない場合はエラー (charへのポインタの配列は，要素が文字ではないため対象外)
    if (!target->type.is_array || target->type.base != BASE_CHAR || target->type.pointer_depth > 0) {
        throw std::string("compiler error: ") + builtin_name + " requires a char array at "
              + loc_to_string(target->loc);
    }
    // 番地が実行時に決まる構造体のメンバ配列(arr[i].name・p->name)は，コード生成が前提とする
    // 「コンパイル時に確定したアドレス」と相容れないためエラー
    if (target->kind == ND_MEMBER_ACCESS && target->children[0]->kind != ND_VAR) {
        throw std::string("compiler error: ") + builtin_name + " does not support an array member whose "
              "address is determined at run time at " + loc_to_string(target->loc);
    }
}

// 演算の対象(名前解決・型注釈済み)がスカラー(整数またはポインタ)であることを検査する
// 配列を丸ごと読み書きするコード生成の仕組みは無く，そのまま通すと先頭ワードだけを読み書きするコードになるため，
// 意味解析の段階でエラーにする．構造体そのものも，1つのレジスタに読み込めず演算できないためエラーにする
// (構造体の代入は全ワードを写す処理で扱うため，呼び出し元がこの検査より先に分岐する)
void Analyzer::check_scalar_operand(const node_t *target, const std::string &operation) {
    if (target->type.is_array || (target->type.base == BASE_STRUCT && target->type.pointer_depth == 0)) {
        throw std::string("compiler error: ") + operation + " is not supported for array or struct at "
              + loc_to_string(target->loc);
    }
}

// 評価した結果の値(整数・ポインタ)を使う式を検査する
// (代入の右辺・引数・戻り値・演算のオペランド等．書き込み先や&の対象として使う式はanalyze_lvalueで検査する)
// 値を持たないvoid(戻り値のない関数呼び出し)・構造体をエラーにし，配列は先頭要素へのポインタとして型を書き込む
// (配列を代入の右辺・引数・演算等に使うと，C言語と同じく先頭要素の番地を表す)
// 構造体・配列の扱いは式文，およびfor文の更新部に書いた式と共通のため，その検査に任せる．
// その検査は構造体の代入式を許すため，ここでは構造体の代入式とvoidを検査する
void Analyzer::analyze_value(node_t *expr) {
    this->analyze_discarded(expr);
    // 構造体の代入式はエラーにする (式の値は左辺の構造体であり，1つのレジスタに読み込めないため)
    if (is_struct_object(expr->type)) {
        throw std::string("compiler error: struct cannot be used as a value; access a member or take its address at ")
              + loc_to_string(expr->loc);
    }
    // void値の場合
    if (expr->type.base == BASE_VOID) {
        throw std::string("compiler error: cannot use void value in expression at ") + loc_to_string(expr->loc);
    }
}

// 式文，およびfor文の更新部に書いた式を検査する
// これらの式は含まれる副作用(*p++;ならpを進めること)のために評価し，求まった値(*p++;ならpが指していた値)は
// 代入にも引数にも使われない．このため式全体が値を持たないvoidであること(f();のような戻り値のない関数呼び出し)も許す．
// 式の途中でvoidの値を使う場合(f() + 1;)は，途中の演算がオペランドを値として検査するためエラーになる．
// ただし評価の過程では値をレジスタへ読み込むため，1つのレジスタに読み込めない構造体そのものは，構造体の代入式を除きエラーにする
// (構造体の代入式は，値をレジスタへ読み込まずに領域どうしで写す)．
// 配列は，関数ポインタの配列なら先頭要素へのポインタの型を持てないためエラーにし，
// それ以外なら中身の代わりに先頭要素の番地を読むよう，先頭要素へのポインタとして型を書き込む
void Analyzer::analyze_discarded(node_t *expr) {
    this->analyze_expr(expr);
    // 構造体そのものは，構造体の代入式を除きエラーにする (全メンバの値を1つのレジスタへ読み込めないため)
    if (is_struct_object(expr->type) && expr->kind != ND_ASSIGN) {
        throw std::string("compiler error: struct cannot be used as a value; access a member or take its address at ")
              + loc_to_string(expr->loc);
    }
    // 関数ポインタの配列はエラーにする (ほかの配列のように先頭要素へのポインタとして扱うと，
    // 関数ポインタへのポインタという対応しない型になるため)
    if (expr->type.is_array && expr->type.base == BASE_FUNC) {
        throw std::string("compiler error: array of function pointers cannot be used as a value "
                          "(pointer to function pointer is not supported) at ") + loc_to_string(expr->loc);
    }
    // 配列の場合 (先頭要素へのポインタとして扱う)
    if (expr->type.is_array) {
        expr->type = decayed_type(expr->type);
        expr->is_decayed = true;
    }
}

// 構造体を写す元の式(構造体の代入の右辺・構造体変数の初期化子)を検査し，名前解決と型注釈を行う
// 型dstの構造体と同じ型の構造体であることを検査する．contextはエラーメッセージ用の写す操作の種類
// 構造体の型を持つ式は，構造体の左辺値と構造体の代入式に限られるため，式の型だけで判定する
// (三項演算子の各分岐は値として検査され，キャストの結果と関数の戻り値は構造体にならないため)
void Analyzer::analyze_struct_source(node_t *src, const type_t &dst, const std::string &context) {
    this->analyze_expr(src);
    // 構造体そのものでない式はエラーにする
    if (!is_struct_object(src->type)) {
        throw std::string("compiler error: cannot convert '") + type_to_string(src->type) + "' to '"
              + type_to_string(dst) + "' in " + context + " at " + loc_to_string(src->loc);
    }
    // 構造体名の異なる構造体はエラーにする
    if (!Analyzer::is_same_type(dst, src->type)) {
        throw std::string("compiler error: incompatible struct types in ") + context + ": expected '"
              + type_to_string(dst) + "' but got '" + type_to_string(src->type) + "' at " + loc_to_string(src->loc);
    }
}

// 書き込み先・番地の取得対象になる式(左辺値)を検査し，名前解決と型注釈を行う
// 値を読み出す側の検査(const変数の値への置き換え・読み出し可否)は当てない．書き込み先に当てると誤るため
void Analyzer::analyze_lvalue(node_t *expr) {
    // 変数の場合
    if (expr->kind == ND_VAR) {
        const symbol_t *sym = this->lookup_symbol(expr->sval);   // 変数のシンボル
        // 変数として見つからない場合 (関数名なら書き換えられない旨を，それ以外は未宣言である旨を示す)
        if (sym == nullptr) {
            const std::string reason = this->func_names_.count(expr->sval)
                                           ? "' is a function and cannot be modified at "
                                           : "' is not declared at ";   // エラーの理由
            throw std::string("compiler error: '") + source_name(expr->sval) + reason + loc_to_string(expr->loc);
        }
        // 実行ファイル用に解析する場合は，ハードウェア変数への書き込みをエラーにする
        this->check_register_access(sym, expr);
        expr->sym  = sym;
        expr->type = sym->type;
        return;
    }
    // 配列要素・構造体メンバ・間接参照の場合 (それぞれのアクセスの検査に名前解決させる)
    if (expr->kind == ND_ARRAY_ACCESS || expr->kind == ND_MEMBER_ACCESS || expr->kind == ND_DEREF) {
        this->analyze_expr(expr);
        return;
    }
    // それ以外(リテラル・演算や関数呼び出しの結果等)は番地を持たない
    throw std::string("compiler error: expression is not a variable, array element, struct member or dereference at ")
          + loc_to_string(expr->loc);
}

// 実行ファイル用に解析する場合に，ハードウェア変数の読み書きをエラーにする
// (実行ファイルのプロセスはユーザーモードで動き，ハードウェア変数を変数として読み書きするのはカーネルモードで動くQosmosだけのため)
void Analyzer::check_register_access(const symbol_t *sym, const node_t *expr) const {
    // 実行ファイル用に解析していて，対象がハードウェア変数の場合
    if (this->is_bin_mode_ && sym->location == LOC_REGISTER) {
        throw std::string("compiler error: hardware variable '") + source_name(sym->name)
              + "' cannot be used in an executable at " + loc_to_string(expr->loc);
    }
}

// 関数呼び出しを検査する (children: [呼び出す関数(関数名または関数ポインタの値を持つ式), 引数...])
// 呼び出す関数が関数名なら直接呼び出し，それ以外は関数ポインタを通した呼び出しとし，
// どちらも呼び出す関数の型が持つシグネチャで引数と戻り値を検査する
void Analyzer::analyze_call(node_t *expr) {
    node_t *callee = expr->children[0];                                                      // 呼び出す関数
    const bool is_direct = callee->kind == ND_VAR && this->func_names_.count(callee->sval);  // 関数名による直接呼び出しか
    // 変数でも関数でもない名前の場合
    if (callee->kind == ND_VAR && !is_direct && this->lookup_symbol(callee->sval) == nullptr) {
        throw std::string("compiler error: call to undefined function '")
              + source_name(callee->sval) + "' at " + loc_to_string(expr->loc);
    }
    // 直接呼び出しの場合 (関数と同名の変数は宣言できないため，関数名は常に関数を指す)
    if (is_direct) {
        // mainの場合 (プログラムの開始点としてだけ実行する関数のため呼び出せない．
        //  ROMのmainは呼び出し元へ復帰しない．
        //  実行ファイルのmainは先頭でグローバル変数の初期化をやり直してしまう)
        if (callee->sval == "main") {
            throw std::string("compiler error: cannot call 'main' at ") + loc_to_string(expr->loc);
        }
        // 呼び出す関数を関数の番地を表すノードに置き換えてその型を書き込み，呼び出しグラフに記録する
        // (番地を値として取得したわけではないため，関数ポインタを通して呼ばれうる関数には加えない)
        callee->kind = ND_FUNC_ADDR;
        callee->type = this->func_pointer_type(callee->sval);
        expr->sval = callee->sval;
        this->call_graph_[this->current_function_].insert(callee->sval);
    }
    // 関数ポインタを通した呼び出しの場合
    else {
        this->analyze_value(callee);
        // 関数ポインタでないものを呼び出した場合
        if (!is_func_pointer(callee->type)) {
            throw std::string("compiler error: called object is not a function or function pointer at ")
                  + loc_to_string(expr->loc);
        }
        this->indirect_call_types_[this->current_function_].push_back(callee->type);
    }

    // 渡す引数の数が，呼び出す関数の引数の数と一致するか検証する
    const func_sig_t &sig = *callee->type.func_sig;       // 呼び出す関数のシグネチャ
    const size_t arg_count = expr->children.size() - 1;   // 引数の個数
    if (arg_count != sig.param_types.size()) {
        const std::string callee_name = is_direct ? "function '" + source_name(expr->sval) + "'" : "function pointer";   // エラーメッセージに書く呼び出す関数
        throw std::string("compiler error: ") + callee_name + " expects "
              + std::to_string(sig.param_types.size()) + " argument(s) but got "
              + std::to_string(arg_count) + " at " + loc_to_string(expr->loc);
    }
    // 渡す各引数を，呼び出す関数の引数の型の格納先へ格納できるか検査する
    // (整数どうしは型が異なっても受け付け，呼び出す関数の引数の型で格納する．値の変換規則が決まっているため，型の一致は検査しない)
    for (size_t i = 0; i < arg_count; i++) {
        node_t *arg = expr->children[i + 1];   // i番目の引数
        // 引数を値として検査し，名前解決と型注釈を行う
        this->analyze_value(arg);
        // 引数の値を，呼び出す関数のi番目の引数の型の格納先へ格納できるか検査する
        Analyzer::check_assignable(sig.param_types[i], arg, "argument " + std::to_string(i + 1));
    }
    expr->type = sig.return_type;
}

// 二項演算を検査し，結果の型を注釈する
// 整数どうしは整数昇格の規則に従い，ポインタを含む演算は加減算・比較・論理演算のみを許す
void Analyzer::analyze_binop(node_t *expr) {
    this->analyze_value(expr->children[0]);
    this->analyze_value(expr->children[1]);
    const type_t &lhs = expr->children[0]->type;       // 左辺の型
    const type_t &rhs = expr->children[1]->type;       // 右辺の型
    const std::string &op = expr->sval;                // 演算子
    const bool is_lhs_pointer = is_pointer_like(lhs);  // 左辺がポインタ(nullptrを含む)か
    const bool is_rhs_pointer = is_pointer_like(rhs);  // 右辺がポインタ(nullptrを含む)か
    // 比較・論理演算か (結果は0/1のint)
    const bool is_boolean = op == "==" || op == "!=" || op == "<" || op == ">"
                         || op == "<=" || op == ">=" || op == "&&" || op == "||";
    // 一致・不一致を比較できる組み合わせか
    const bool is_equality_comparable =
        // 左辺がポインタ(nullptrを含む)である
        is_lhs_pointer
        // 右辺がポインタ(nullptrを含む)である
        && is_rhs_pointer
        // 左辺がnullptrである
        && (lhs.base == BASE_NULLPTR
            // 右辺がnullptrである
            || rhs.base == BASE_NULLPTR
            // 両辺が同じ型である
            || Analyzer::is_same_type(lhs, rhs));

    // 整数どうしの場合 (演算の符号で，符号付きで演算するならint，符号なしならunsigned int)
    if (!is_lhs_pointer && !is_rhs_pointer) {
        expr->type = type_t{BASE_INT, is_boolean || is_signed_operation(op, lhs, rhs)};
        return;
    }
    // 論理演算の場合 (ポインタはnullptrを偽として真偽を判定する)
    if (op == "&&" || op == "||") {
        expr->type = type_t{BASE_INT, true};
        return;
    }
    // 一致の比較の場合 (同じ型のポインタどうしか，ポインタとnullptrに限る)
    if (op == "==" || op == "!=") {
        if (!is_equality_comparable) {
            throw std::string("compiler error: comparison between '") + type_to_string(lhs) + "' and '"
                  + type_to_string(rhs) + "' at " + loc_to_string(expr->loc);
        }
        expr->type = type_t{BASE_INT, true};
        return;
    }
    // 大小比較の場合 (同じ配列を指す同じ型のポインタどうしに限る)
    if (is_boolean) {
        // 関数ポインタを含み，一致・不一致なら比較できる組み合わせか
        // (関数の番地はメモリの番地とは別の空間のため，大小に意味を持たない．一致・不一致でも比較できない組み合わせは，
        //  '=='か'!='に直しても通らないため，ここでは除き，大小を比較できない組み合わせとして型の不一致のエラーにする)
        const bool is_func_pointer_ordering =
            // 一致・不一致なら比較できる組み合わせである
            is_equality_comparable
            // 左辺が関数ポインタである
            && (is_func_pointer(lhs)
                // 右辺が関数ポインタである
                || is_func_pointer(rhs));
        // 関数ポインタを含み，一致・不一致なら比較できる組み合わせの場合
        if (is_func_pointer_ordering) {
            throw std::string("compiler error: function pointer can only be compared with '==' or '!=' at ")
                  + loc_to_string(expr->loc);
        }
        // 大小を比較できない組み合わせの場合
        if (
            // 左辺がデータのポインタでない (nullptrとの大小は意味を持たない)
            !is_pointer_value(lhs)
            // 両辺の型が異なる
            || !Analyzer::is_same_type(lhs, rhs)) {
            throw std::string("compiler error: comparison between '") + type_to_string(lhs) + "' and '"
                  + type_to_string(rhs) + "' at " + loc_to_string(expr->loc);
        }
        expr->type = type_t{BASE_INT, true};
        return;
    }
    // ポインタに整数を足し引きする場合 (ポインタ+整数・整数+ポインタ・ポインタ-整数)
    const bool is_pointer_offset =
        (op == "+" || op == "-") && is_pointer_value(lhs) && !is_func_pointer(lhs) && !is_rhs_pointer;   // ポインタ±整数か
    // (加算は左右を入れ替えても結果が同じ(n + pとp + nは同じ番地)ため，C言語と同じく整数+ポインタも許す．
    //  整数-ポインタは意味を持たないため許さない)
    const bool is_offset_pointer =
        op == "+" && !is_lhs_pointer && is_pointer_value(rhs) && !is_func_pointer(rhs);                  // 整数+ポインタか
    if (is_pointer_offset || is_offset_pointer) {
        expr->type = is_pointer_offset ? lhs : rhs;   // 結果は足し引きされるポインタの型
        return;
    }
    // ポインタどうしの差の場合 (同じ配列を指す同じ型のポインタどうしで，間の要素数をintで返す)
    if (op == "-" && is_pointer_value(lhs) && !is_func_pointer(lhs) && Analyzer::is_same_type(lhs, rhs)) {
        expr->type = type_t{BASE_INT, true};
        return;
    }
    // それ以外の演算にポインタを使った場合
    throw std::string("compiler error: invalid operands to binary '") + op + "' ('" + type_to_string(lhs)
          + "' and '" + type_to_string(rhs) + "') at " + loc_to_string(expr->loc);
}

// 構造体のメンバを名前から探す (見つからなければexprの位置でエラー)
const struct_member_t &Analyzer::find_member(const std::string &struct_name, const node_t *expr) const {
    for (const struct_member_t &member : this->struct_defs_.at(struct_name).members) {
        if (member.name == expr->sval) return member;
    }
    throw std::string("compiler error: '") + struct_type_name(struct_name)
          + "' has no member '" + expr->sval + "' at " + loc_to_string(expr->loc);
}

// 関数名を値として書いた式の型(その関数を指す関数ポインタの型)を返す
type_t Analyzer::func_pointer_type(const std::string &name) const {
    type_t type;
    type.base = BASE_FUNC;
    type.pointer_depth = 1;
    type.func_sig = this->func_sigs_.at(name);
    return type;
}

// 式srcの値を，型dstの格納先(代入・初期化する変数，関数の引数，戻り値)へ格納できるか検査する
// 整数どうしは型が異なっても格納でき(格納先の型の幅で格納する)，格納先と値のどちらかがポインタ(nullptrを含む)の
// 場合のみ，ポインタと整数の取り違えと指す先の型の違いを検査する
void Analyzer::check_assignable(const type_t &dst, const node_t *src, const std::string &context) {
    const type_t &value = src->type;   // 格納する値の型
    // 格納先がポインタの場合 (指す先の型が一致するポインタか，nullptrのみ格納できる)
    if (is_pointer_value(dst)) {
        // nullptrの場合 (どのポインタにも格納できる)
        if (value.base == BASE_NULLPTR) return;
        // 整数を格納しようとした場合 (ポインタと整数の間に暗黙の変換はなく，0もヌルポインタとしては扱わない)
        if (!is_pointer_value(value)) {
            throw std::string("compiler error: cannot convert '") + type_to_string(value) + "' to '"
                  + type_to_string(dst) + "' in " + context + " (use nullptr for a null pointer) at "
                  + loc_to_string(src->loc);
        }
        // 指す先の型が異なる場合
        if (!Analyzer::is_same_type(dst, value)) {
            throw std::string("compiler error: incompatible pointer types in ") + context + ": expected '"
                  + type_to_string(dst) + "' but got '" + type_to_string(value) + "' at " + loc_to_string(src->loc);
        }
        return;
    }
    // 格納先が整数で，ポインタを格納しようとした場合 (ポインタと整数の間に暗黙の変換はない)
    if (is_pointer_like(value)) {
        throw std::string("compiler error: cannot convert '") + type_to_string(value) + "' to '"
              + type_to_string(dst) + "' in " + context + " at " + loc_to_string(src->loc);
    }
}

// 2つの型が(ポインタの指す先を含め)同じかを返す
// 整数型は符号も含めて比べる(指す先の型で読み書きの幅と符号拡張が決まるため)
bool Analyzer::is_same_type(const type_t &a, const type_t &b) {
    // 基本型・ポインタの段数・配列かどうかのいずれかが異なる場合
    if (a.base != b.base || a.pointer_depth != b.pointer_depth || a.is_array != b.is_array) return false;
    // 構造体の場合
    if (a.base == BASE_STRUCT) return a.struct_name == b.struct_name;
    // 関数ポインタの場合 (戻り値型と引数型の並びが一致すること)
    if (a.base == BASE_FUNC) {
        const func_sig_t &sig_a = *a.func_sig;   // aのシグネチャ
        const func_sig_t &sig_b = *b.func_sig;   // bのシグネチャ
        // 戻り値型が異なる場合
        if (!Analyzer::is_same_type(sig_a.return_type, sig_b.return_type)) return false;
        // 引数の個数が異なる場合
        if (sig_a.param_types.size() != sig_b.param_types.size()) return false;
        // 引数の型を先頭から順に比べ，1つでも異なる場合
        for (size_t i = 0; i < sig_a.param_types.size(); i++) {
            if (!Analyzer::is_same_type(sig_a.param_types[i], sig_b.param_types[i])) return false;
        }
        return true;
    }
    // 整数型の場合 (符号の有無も一致すること)
    return a.is_signed == b.is_signed;
}

// 式を検査し，名前解決と型注釈を行う
// ノード種別ごとに固有の検査を行い，子を持つノードは子へ再帰する．
//   リテラル: 末端なので何もしない
//   変数参照・代入・インクリメント/デクリメント・関数呼び出し: それぞれ固有の検査を行う
//   二項演算・三項演算など(default): 固有の検査はなく，子を再帰検査するだけ
// 式文(a + b; のような文)もanalyze_stmtからこの関数で検査される
// 配列は配列の型のまま注釈する．値として使う文脈では，呼び出し側がanalyze_valueで先頭要素へのポインタとして扱う
void Analyzer::analyze_expr(node_t *expr) {
    switch (expr->kind) {
        // リテラル: 検査は不要だが，後段のコード生成のため型を注釈する
        case ND_INT_LIT:
            // 整数リテラルはintまたはunsigned int
            expr->type = type_t{BASE_INT, is_signed_literal(expr->ival)};
            return;
        case ND_CHAR_LIT:
            expr->type = type_t{BASE_CHAR, true};   // 文字リテラルはchar(符号付き)
            return;
        // nullptr: どのポインタ型とも比較・代入できる専用の型を持つ
        case ND_NULLPTR:
            expr->type = type_t{BASE_NULLPTR};
            return;
        // 関数の番地: 型は注釈済み (直接呼び出しの呼び出し先として置き換えた後に，再び検査される場合)
        case ND_FUNC_ADDR:
            return;

        // 文字列リテラル: 匿名のグローバルchar配列としてメモリを確保する
        case ND_STRING_LIT: {
            // サイズは文字列長 + 1(ヌル終端)
            type_t str_type = {BASE_CHAR, true, true, static_cast<int>(expr->sval.size()) + 1};
            const int bytes = Analyzer::calc_array_words(str_type) * 4;   // 文字列が占めるバイト数
            symbol_t *sym = new symbol_t{"", str_type, LOC_GLOBAL,
                                         this->alloc_var(bytes, LOC_GLOBAL), true, false};
            expr->sym = sym;
            expr->type = str_type;
            return;
        }

        // sizeof: 型のバイト数をコンパイル時に確定するintリテラルとして扱う (実行時命令は生成しない)
        case ND_SIZEOF: {
            int size;
            if (expr->children.empty()) {
                // sizeof(型名): パーサがexpr->typeに型を格納済み
                size = type_size_bytes(expr->type, this->struct_defs_);
            } else {
                // sizeof(変数名): 値ではなく型だけが必要なのでND_VARのみ許可する
                // (analyze_exprではなくlookup_symbolで直接型を取得する．readable=falseの
                //  書き込み専用ハードウェア変数(LED等)もsizeofの対象になり得るため)
                node_t *inner = expr->children[0];
                if (inner->kind != ND_VAR) {
                    throw std::string("compiler error: sizeof argument must be a type name or "
                                       "variable name at ") + loc_to_string(inner->loc);
                }
                const symbol_t *sym = this->lookup_symbol(inner->sval);
                if (sym == nullptr) {
                    throw std::string("compiler error: use of undeclared identifier '")
                          + source_name(inner->sval) + "' at " + loc_to_string(inner->loc);
                }
                inner->sym  = sym;
                inner->type = sym->type;
                size = type_size_bytes(sym->type, this->struct_defs_);
            }
            expr->ival = size;
            expr->type = type_t{BASE_INT, true};   // sizeofの結果はint
            return;
        }

        // 変数参照: 名前を解決し，読み出し可能か確認する
        case ND_VAR: {
            const symbol_t *sym = this->lookup_symbol(expr->sval);
            if (sym == nullptr) {
                // 関数名の場合 (呼び出しの括弧を付けずに書いた関数名は，その関数の番地(関数ポインタ)として扱う)
                if (this->func_names_.count(expr->sval)) {
                    // mainの場合 (プログラムの開始点としてだけ実行する関数のため，呼び出す手段を与えない．
                    //  呼び出せない理由は直接呼び出しの検査と同じ)
                    if (expr->sval == "main") {
                        throw std::string("compiler error: cannot take the address of 'main' at ")
                              + loc_to_string(expr->loc);
                    }
                    expr->kind = ND_FUNC_ADDR;
                    expr->type = this->func_pointer_type(expr->sval);
                    this->addr_taken_funcs_.insert(expr->sval);
                    return;
                }
                throw std::string("compiler error: use of undeclared identifier '")
                      + source_name(expr->sval) + "' at " + loc_to_string(expr->loc);
            }
            // 実行ファイル用に解析する場合は，ハードウェア変数の読み出しをエラーにする
            this->check_register_access(sym, expr);
            // 読み出しが禁止された変数の場合
            if (!sym->readable) {
                throw std::string("compiler error: '") + source_name(expr->sval)
                      + "' is not readable at " + loc_to_string(expr->loc);
            }
            // const変数はメモリを持たないため，参照そのものを値の整数リテラルに置き換える
            // (式の中での符号の扱いが変わらないよう，リテラルの型は宣言した型のままにする)
            if (sym->location == LOC_CONST) {
                expr->kind = ND_INT_LIT;
                expr->ival = Analyzer::const_symbol_value(sym);
                expr->type = sym->type;
                expr->type.is_const = false;
                return;
            }
            expr->sym  = sym;        // 名前解決の結果を結びつける
            expr->type = sym->type;  // 型を注釈する
            return;
        }

        // 番地の取得 &x: 対象が番地を持つ左辺値であることを確かめ，指す先をその型とするポインタの型を付ける
        case ND_ADDR_OF: {
            node_t *operand = expr->children[0];   // 番地を取る式
            // 関数名の場合 (関数の番地は&を付けずに関数名だけで書く．同じ値の書き方を1つにするため&は受け付けない)
            if (operand->kind == ND_VAR && this->func_names_.count(operand->sval)) {
                throw std::string("compiler error: cannot apply '&' to function '") + source_name(operand->sval)
                      + "'; write the function name alone to get its address at " + loc_to_string(expr->loc);
            }
            this->analyze_lvalue(operand);
            // ハードウェア変数・const変数の場合 (メモリ上の番地を持たないため)
            if (operand->kind == ND_VAR && operand->sym->location != LOC_GLOBAL
                && operand->sym->location != LOC_LOCAL && operand->sym->location != LOC_PARAM) {
                throw std::string("compiler error: cannot take the address of '") + source_name(operand->sval)
                      + "' (it has no memory address) at " + loc_to_string(expr->loc);
            }
            // 関数ポインタの配列そのものの番地を取る場合は，書き換え方を案内せずにエラーにする
            // (配列へのポインタも，先頭要素の番地に当たる関数ポインタへのポインタも，対応しない型であるため)
            if (operand->type.is_array && operand->type.base == BASE_FUNC) {
                throw std::string("compiler error: cannot take the address of an array of function pointers at ")
                      + loc_to_string(expr->loc);
            }
            // 関数ポインタ以外の配列そのもの(&arr)の番地を取る場合は，先頭要素と要素の番地の書き方を案内してエラーにする
            // (配列へのポインタに対応しないため．先頭要素の番地は配列の名前arrだけで書け，要素の番地は&arr[i]で取れる)
            if (operand->type.is_array) {
                throw std::string("compiler error: cannot take the address of an array; "
                                   "use the array itself or the address of its first element at ")
                      + loc_to_string(expr->loc);
            }
            // 関数ポインタの場合 (関数ポインタへのポインタは非対応)
            if (is_func_pointer(operand->type)) {
                throw std::string("compiler error: pointer to function pointer is not supported at ")
                      + loc_to_string(expr->loc);
            }
            expr->type = operand->type;
            expr->type.is_const = false;
            expr->type.pointer_depth++;
            return;
        }

        // 間接参照 *p: ポインタの指す先を表す (読み書きの対象は指す先の型になる)
        case ND_DEREF: {
            node_t *pointer = expr->children[0];   // 間接参照するポインタの式
            this->analyze_value(pointer);
            // 関数ポインタの場合 (指す先の関数は値として読み書きできず，呼び出しは関数ポインタのままfp(x)と書くため)
            if (is_func_pointer(pointer->type)) {
                throw std::string("compiler error: cannot dereference a function pointer; call it directly at ")
                      + loc_to_string(expr->loc);
            }
            // ポインタの値でない場合 (整数・nullptr等．nullptrはどのポインタにも入れられる値であり，
            // 指す先の型を持たないため間接参照できない)
            if (!is_pointer_value(pointer->type)) {
                throw std::string("compiler error: cannot dereference '") + type_to_string(pointer->type)
                      + "' at " + loc_to_string(expr->loc);
            }
            expr->type = pointee_type(pointer->type);
            return;
        }

        // キャスト (型名)式: 変換する式の型から，キャストした型へ変換できるかを確かめる (型は構文解析が注釈済み)
        // 整数どうし・整数とポインタ(関数ポインタを含む)・データのポインタどうし・同じ型の関数ポインタどうしを変換できる
        case ND_CAST: {
            node_t *operand = expr->children[0];   // 変換する式
            this->analyze_value(operand);
            // nullptrの場合はエラーにする
            // (どのポインタへもキャストせずに格納でき，整数へ変換してもnullptrを表すために選んだビット列を得るだけのため)
            if (operand->type.base == BASE_NULLPTR) {
                throw std::string("compiler error: cannot cast nullptr at ") + loc_to_string(expr->loc);
            }
            // データのポインタと関数ポインタの間の場合はエラーにする
            // (データの番地はメモリのバイト単位，関数の番地は命令indexで，指す空間が異なるため)
            if (is_pointer_value(operand->type) && is_pointer_value(expr->type)
                && is_func_pointer(operand->type) != is_func_pointer(expr->type)) {
                throw std::string("compiler error: cannot cast '") + type_to_string(operand->type) + "' to '"
                      + type_to_string(expr->type) + "' (convert through an integer) at " + loc_to_string(expr->loc);
            }
            // 型の異なる関数ポインタどうしの場合はエラーにする
            // (変換した関数ポインタを呼ぶと，呼び出す関数と引数・戻り値の型が食い違うため)
            if (is_func_pointer(operand->type) && is_func_pointer(expr->type)
                && !Analyzer::is_same_type(operand->type, expr->type)) {
                throw std::string("compiler error: cannot cast '") + type_to_string(operand->type) + "' to '"
                      + type_to_string(expr->type) + "' (function pointer types differ) at " + loc_to_string(expr->loc);
            }
            // キャストした型に構造体名が現れる場合は，その構造体が定義済みであることを確かめる
            this->check_struct_exists(expr->type, expr->loc);
            return;
        }

        // 構造体メンバアクセス(a.b)の意味解析．メンバの型(expr->type)と，読み書き先を求めるための情報を確定させる
        // 基底(a)の形で次の4つの経路に分かれる
        //   (1) 単一の構造体変数 entry.member: 番地がコンパイル時に決まるため，メンバの番地を持つシンボル
        //       (名前・型・番地・読み書き可否をまとめた，名前解決の結果)を合成する
        //   (2) 構造体配列・構造体ポインタ変数の要素 arr[i].member・p[i].member
        //   (3) 構造体ポインタの指す先 p->member・(*p).member
        //   (4) 基底の式に添字を付けた要素 s.items[i].member・(*pp)[i].member
        //   (2)〜(4)は番地が実行時に決まるため，番地はコード生成が構造体定義から求めたメンバのオフセットを使って求める
        case ND_MEMBER_ACCESS: {
            node_t *base = expr->children[0];   // メンバの前についている構造体変数・構造体配列要素・間接参照

            // (3) 構造体ポインタの指す先のメンバ: p->member，(*p).member
            if (base->kind == ND_DEREF) {
                this->analyze_expr(base);
                // 指す先が構造体でない場合
                if (base->type.base != BASE_STRUCT || base->type.pointer_depth != 0) {
                    throw std::string("compiler error: member access requires a pointer to struct, but got '")
                          + type_to_string(base->children[0]->type) + "' at " + loc_to_string(expr->loc);
                }
                // メンバの型を注釈する (番地はコード生成側で，ポインタの値とメンバのオフセットから実行時計算する)
                expr->type = this->find_member(base->type.struct_name, expr).type;
                return;
            }

            // (4) 基底の式に添字を付けた要素のメンバ: s.items[i].member，(*pp)[i].member
            if (base->kind == ND_ARRAY_ACCESS && base->children.size() == 2) {
                this->analyze_expr(base);
                // 要素が構造体でない場合
                if (base->type.base != BASE_STRUCT || base->type.pointer_depth != 0) {
                    throw std::string("compiler error: member access requires a struct, but got '")
                          + type_to_string(base->type) + "' at " + loc_to_string(expr->loc);
                }
                expr->type = this->find_member(base->type.struct_name, expr).type;
                return;
            }

            const symbol_t *base_sym;           // 基底(構造体変数・構造体配列全体・構造体ポインタ)のシンボル
            if (base->kind == ND_ARRAY_ACCESS) {
                // (2) 構造体配列の要素へのメンバアクセス: arr[i].member (構造体ポインタの添字p[i].memberを含む)
                base_sym = this->lookup_symbol(base->sval);   // 配列全体を名前解決する
                if (base_sym == nullptr) {
                    throw std::string("compiler error: use of undeclared identifier '")
                          + source_name(base->sval) + "' at " + loc_to_string(base->loc);
                }
                // 構造体の配列でも構造体へのポインタでもない変数へのarr[i].member形式のアクセスは禁止する
                const bool is_struct_array = base_sym->type.is_array && base_sym->type.base == BASE_STRUCT
                                          && base_sym->type.pointer_depth == 0;   // 構造体の配列か
                const bool is_struct_pointer = is_pointer_value(base_sym->type) && base_sym->type.base == BASE_STRUCT
                                            && base_sym->type.pointer_depth == 1;   // 構造体へのポインタか
                if (!is_struct_array && !is_struct_pointer) {
                    throw std::string("compiler error: '") + source_name(base->sval)
                          + "' is not an array of struct at " + loc_to_string(base->loc);
                }
                base->sym  = base_sym;         // 配列全体のシンボルを結びつける
                base->type = base_sym->type;   // 型を注釈する
                // 添字(実行時に評価される)を検査する (void値・ポインタは添字に使えない)
                node_t *index_expr = base->children[0];
                this->analyze_value(index_expr);
                if (is_pointer_like(index_expr->type)) {
                    throw std::string("compiler error: array index must be an integer at ")
                          + loc_to_string(index_expr->loc);
                }
            } else {
                // (1) 単一の構造体変数へのメンバアクセス: entry.member
                base_sym = this->lookup_symbol(base->sval);   // 構造体変数自体を名前解決する
                if (base_sym == nullptr) {
                    throw std::string("compiler error: use of undeclared identifier '")
                          + source_name(base->sval) + "' at " + loc_to_string(base->loc);
                }
                // 構造体へのポインタの場合 (指す先のメンバは->で参照する)
                if (base_sym->type.base == BASE_STRUCT && is_pointer_value(base_sym->type)) {
                    throw std::string("compiler error: '") + source_name(base->sval)
                          + "' is a pointer to struct; use '->' to access its member at " + loc_to_string(base->loc);
                }
                // 構造体型でない変数へのメンバアクセス(例: intの変数にx.yと書く)は禁止する
                if (base_sym->type.base != BASE_STRUCT || base_sym->type.pointer_depth != 0) {
                    throw std::string("compiler error: '") + source_name(base->sval)
                          + "' is not a struct at " + loc_to_string(base->loc);
                }
                base->sym  = base_sym;         // 名前解決の結果を結びつける
                base->type = base_sym->type;   // 型を注釈する
            }

            // 構造体定義からメンバ名が一致するものを探す (定義に存在しないメンバ名を指定した場合はエラー)
            const struct_member_t &member = this->find_member(base_sym->type.struct_name, expr);

            if (base->kind == ND_ARRAY_ACCESS) {
                // (2) 配列全体のシンボルとメンバの型を注釈する (番地はコード生成側で，メンバのオフセットから実行時計算する)
                expr->sym  = base_sym;
                expr->type = member.type;
            } else {
                // (1) 構造体変数の番地にメンバのオフセットを加えた番地を持つシンボルを合成する
                // (置き場所(location)・読み書き可否は構造体変数自身のものをそのまま引き継ぐ)
                symbol_t *sym = new symbol_t{
                    source_name(base_sym->name) + "." + expr->sval,             // エラーメッセージ表示用の名前(例: "p.x")
                    member.type,                                   // メンバの型 (スカラー・ポインタまたは固定長配列)
                    base_sym->location,
                    base_sym->address + member.offset_words * 4,   // 番地 = 構造体変数の番地 + メンバのオフセット
                    base_sym->readable,
                    base_sym->writable,
                };
                expr->sym  = sym;
                expr->type = member.type;
            }
            return;
        }

        // 代入: 左辺は書き込み可能なスカラー(整数またはポインタ)か構造体そのものの左辺値でなければならない
        case ND_ASSIGN: {
            node_t *lhs = expr->children[0];   // 代入先(左辺)
            // 左辺を名前解決する
            // (変数はanalyze_exprの変数参照を通さない．値を読み出す側の検査であり，const変数を値のリテラルに置き換え，
            //  読み出し不可の変数をエラーにする．書き込み先にその検査を当てると誤るが，
            //  読み出し側では必要な振る舞いのため，analyze_expr自体は変えられない)
            this->analyze_lvalue(lhs);
            // 構造体そのものへの代入は，右辺の構造体の全ワードを写す単純代入(=)として検査する
            if (is_struct_object(lhs->type)) {
                // 複合代入はエラーにする (構造体には演算を定めていないため)
                if (expr->sval != "=") {
                    throw std::string("compiler error: '") + expr->sval + "' is not supported for struct at "
                          + loc_to_string(expr->loc);
                }
                // 右辺を，左辺と同じ構造体名の構造体を写す元として検査する
                this->analyze_struct_source(expr->children[1], lhs->type, "assignment");
                // 代入式の型を左辺の型にする (代入式の値は左辺の構造体のため)
                expr->type = lhs->type;
                return;
            }
            // 配列そのものへの代入を禁止する
            Analyzer::check_scalar_operand(lhs, "assignment");
            // 書き込みできない左辺には代入できない (シンボルを持たないポインタの指す先は，常に書き込める)
            if (lhs->sym != nullptr && !lhs->sym->writable) {
                throw std::string("compiler error: '") + source_name(lhs->sym->name)
                      + "' is not writable at " + loc_to_string(lhs->loc);
            }
            // 複合代入(+=等)は左辺を読みもするので，読み出し可能でもなければならない
            if (expr->sval != "=" && lhs->sym != nullptr && !lhs->sym->readable) {
                throw std::string("compiler error: '") + source_name(lhs->sym->name)
                      + "' is not readable at " + loc_to_string(lhs->loc);
            }
            node_t *rhs = expr->children[1];  // 右辺
            this->analyze_value(rhs);         // 右辺を検査する (void関数の戻り値(値を持たない)を代入することはできない)
            // 単純代入の場合 (右辺を左辺の型の格納先へ格納できること)
            if (expr->sval == "=") {
                Analyzer::check_assignable(lhs->type, rhs, "assignment");
            }
            // ポインタへの複合代入の場合 (整数の+=/-=で指す先をずらすことのみ許す)
            else if (is_pointer_value(lhs->type)) {
                if ((expr->sval != "+=" && expr->sval != "-=") || is_func_pointer(lhs->type)
                    || is_pointer_like(rhs->type)) {
                    throw std::string("compiler error: invalid operands to '") + expr->sval + "' ('"
                          + type_to_string(lhs->type) + "' and '" + type_to_string(rhs->type) + "') at "
                          + loc_to_string(expr->loc);
                }
            }
            // 整数への複合代入に，ポインタを使った場合
            else if (is_pointer_like(rhs->type)) {
                throw std::string("compiler error: invalid operands to '") + expr->sval + "' ('"
                      + type_to_string(lhs->type) + "' and '" + type_to_string(rhs->type) + "') at "
                      + loc_to_string(expr->loc);
            }
            // 代入式の値の型は左辺の型とする
            expr->type = lhs->type;
            return;
        }

        // インクリメント・デクリメント: 対象は読み書き両方可能なスカラー(整数またはポインタ)の左辺値でなければならない
        case ND_UNOP:
        case ND_POST_UNOP:
            if (expr->sval == "++" || expr->sval == "--") {
                node_t *operand = expr->children[0];
                this->analyze_lvalue(operand);
                Analyzer::check_scalar_operand(operand, "'" + expr->sval + "'");
                // 関数ポインタの場合 (関数の番地をずらす意味がないため)
                if (is_func_pointer(operand->type)) {
                    throw std::string("compiler error: '") + expr->sval
                          + "' is not supported for function pointer at " + loc_to_string(expr->loc);
                }
                // 読み書きできない対象の場合 (シンボルを持たないポインタの指す先は，常に読み書きできる)
                if (operand->sym != nullptr && (!operand->sym->readable || !operand->sym->writable)) {
                    throw std::string("compiler error: '") + source_name(operand->sym->name)
                          + "' is not readable and writable at " + loc_to_string(expr->loc);
                }
                expr->type = operand->type;
                return;
            }
            // その他の前置単項演算子(-, +, !, ~): 子を検査し，void値の使用を禁止する
            this->analyze_value(expr->children[0]);
            // ポインタの場合 (!はnullptrかどうかの判定として許し，-・+・~は値に意味がないためエラー)
            if (expr->sval != "!" && is_pointer_like(expr->children[0]->type)) {
                throw std::string("compiler error: invalid operand to unary '") + expr->sval + "' ('"
                      + type_to_string(expr->children[0]->type) + "') at " + loc_to_string(expr->loc);
            }
            // !の結果は0/1のint，それ以外はオペランドを整数昇格した型
            expr->type = type_t{BASE_INT, expr->sval == "!" || is_promoted_signed(expr->children[0]->type)};
            return;

        // 関数呼び出し: 直接呼び出しか関数ポインタ経由かを判定し，引数と戻り値を検査する
        case ND_CALL:
            this->analyze_call(expr);
            return;

        // 組み込み関数streq: 2つのchar配列(直接配列)の内容が一致するか比較する
        case ND_STREQ: {
            node_t *lhs = expr->children[0];
            node_t *rhs = expr->children[1];
            this->check_char_array_operand(lhs, "streq");
            this->check_char_array_operand(rhs, "streq");
            // streqは0/1のint値を返す(if文の条件式等にそのまま使える)
            expr->type = type_t{BASE_INT, true};
            return;
        }

        // 組み込み関数strcopy: 第2引数(src)の内容を第1引数(dst)へヌル終端付きでコピーする
        case ND_STRCOPY: {
            node_t *dst = expr->children[0];
            node_t *src = expr->children[1];
            this->check_char_array_operand(dst, "strcopy");
            this->check_char_array_operand(src, "strcopy");
            if (!dst->sym->writable) {
                throw std::string("compiler error: '") + source_name(dst->sym->name)
                      + "' is not writable at " + loc_to_string(dst->loc);
            }
            // strcopyは値を返さない(void)．戻り値を式として使うコードを既存のvoidチェック経路で検出させる
            expr->type = type_t{BASE_VOID, true};
            return;
        }

        // 組み込み関数syscall: システムコールを呼び，Qosmosが返した戻り値(int)を返す
        // 番号と引数はintの引数である(ポインタはintへキャストして渡す)
        case ND_SYSCALL:
            for (size_t i = 0; i < expr->children.size(); i++) {
                // 番号・引数を値として検査し，名前解決と型注釈を行う
                this->analyze_value(expr->children[i]);
                // intの格納先へ格納できるか検査する(メッセージでは，番号と，それに続く引数を1から数えて呼び分ける)
                Analyzer::check_assignable(type_t{BASE_INT, true}, expr->children[i],
                                           i == 0 ? std::string("syscall number") : "syscall argument " + std::to_string(i));
            }
            // Qosmosが返す戻り値の型(int)を，式の型にする
            expr->type = type_t{BASE_INT, true};
            return;

        // 組み込み関数sysret: ユーザーモードへ戻る．値を返さない(void)
        case ND_SYSRET:
            // 実行ファイル用に解析する場合はエラーにする
            // (実行ファイルのプロセスはユーザーモードで動き，ユーザーモードへ戻る命令はユーザーモードで実行すると例外になるため)
            if (this->is_bin_mode_) {
                throw std::string("compiler error: 'sysret' cannot be used in an executable at ")
                      + loc_to_string(expr->loc);
            }
            expr->type = type_t{BASE_VOID, true};
            return;

        // 配列要素アクセス: 添字を付ける対象(配列またはポインタ)の名前解決とインデックス式の検査を行う
        // 配列変数・ポインタ変数はsval(変数名)で解決し，それ以外(メンバ・間接参照・ポインタの配列の要素)は
        // 基底の式children[1]を検査して解決する
        case ND_ARRAY_ACCESS: {
            type_t base_type;   // 添字を付ける対象(配列またはポインタ)の型
            if (expr->children.size() == 2) {
                // 基底の式: children[1]を検査させる．
                // 基底が構造体のメンバの場合，symは通常のメンバなら「メンバ自身」，構造体配列要素のメンバなら
                // 「配列全体」を指す(コード生成でのアドレス計算用)ため，配列判定・要素型には
                // 基底の型(常にメンバ自身の型)を使う
                node_t *base = expr->children[1];
                this->analyze_expr(base);
                expr->sym = base->sym;
                base_type = base->type;
            } else {
                // 配列変数・ポインタ変数: svalに入っている変数名で名前解決する
                const symbol_t *sym = this->lookup_symbol(expr->sval);
                if (sym == nullptr) {
                    throw std::string("compiler error: use of undeclared identifier '")
                          + source_name(expr->sval) + "' at " + loc_to_string(expr->loc);
                }
                expr->sym = sym;
                base_type = sym->type;
            }
            // 要素の型を求める
            // (構造体の配列の要素・構造体へのポインタに添字を付けた要素(p[i])は構造体そのものであり，
            //  メンバアクセス・&・構造体の代入を介してのみ使える．値として使った場合は，値として使う式の検査がエラーにする)
            if (base_type.is_array) {
                expr->type = base_type;
                expr->type.is_array = false;
                expr->type.array_size = 0;
            } else if (is_func_pointer(base_type)) {
                // 関数ポインタに添字を付けた場合 (関数の番地は，要素を並べたメモリ上の領域を指さないため)
                throw std::string("compiler error: function pointer cannot be indexed at ") + loc_to_string(expr->loc);
            } else if (is_pointer_value(base_type)) {
                expr->type = pointee_type(base_type);
            } else {
                const std::string name = expr->sval.empty() ? "expression" : "'" + source_name(expr->sval) + "'";   // エラーメッセージに書く対象
                throw std::string("compiler error: ") + name
                      + " is not an array or pointer at " + loc_to_string(expr->loc);
            }
            // 添字の式を検査する (void値(戻り値のない関数呼び出し)・ポインタは添字に使えない)
            node_t *index_expr = expr->children[0];   // 添字の式
            this->analyze_value(index_expr);
            if (is_pointer_like(index_expr->type)) {
                throw std::string("compiler error: array index must be an integer at ")
                      + loc_to_string(index_expr->loc);
            }
            return;
        }

        // 二項演算: 両辺を値として検査し，整数・ポインタの組み合わせに応じて結果の型を決める
        case ND_BINOP:
            this->analyze_binop(expr);
            return;

        // 三項演算 a ? b : c: 条件・両分岐を値として検査し，両分岐の型から結果の型を決める
        case ND_TERNARY: {
            this->analyze_value(expr->children[0]);
            this->analyze_value(expr->children[1]);
            this->analyze_value(expr->children[2]);
            const type_t &then_type = expr->children[1]->type;   // then節の型
            const type_t &else_type = expr->children[2]->type;   // else節の型
            // 整数どうしの場合 (結果は両方の分岐の値が昇格後intならint，そうでなければunsigned int)
            if (!is_pointer_like(then_type) && !is_pointer_like(else_type)) {
                expr->type = type_t{BASE_INT, is_promoted_signed(then_type) && is_promoted_signed(else_type)};
                return;
            }
            // ポインタを含む場合 (同じ型のポインタどうし，またはポインタとnullptrに限り，結果はそのポインタの型)
            const bool is_then_null = then_type.base == BASE_NULLPTR;   // then節がnullptrか
            const bool is_else_null = else_type.base == BASE_NULLPTR;   // else節がnullptrか
            const bool is_compatible = is_pointer_like(then_type) && is_pointer_like(else_type)
                && (is_then_null || is_else_null || Analyzer::is_same_type(then_type, else_type));   // 両分岐の型が揃うか
            if (!is_compatible) {
                throw std::string("compiler error: type mismatch in conditional expression ('")
                      + type_to_string(then_type) + "' and '" + type_to_string(else_type) + "') at "
                      + loc_to_string(expr->loc);
            }
            expr->type = is_then_null ? else_type : then_type;
            return;
        }

        // 到達しない (式ノードの全種類は上記いずれかのcaseで処理される)．
        // 将来式ノードを追加した際に検査漏れとなるのを防ぐため，未対応として即エラーにする
        default:
            throw std::string("compiler error: unsupported expression node kind at ")
                  + loc_to_string(expr->loc);
    }
}

// 名前からシンボルを探す (内側のローカルスコープから順に，最後にグローバル・ハードウェア変数)
const symbol_t *Analyzer::lookup_symbol(const std::string &name) const {
    // ローカルスコープを内側から外側へ探す
    for (auto it = this->scopes_.rbegin(); it != this->scopes_.rend(); ++it) {
        const auto found = it->find(name);
        if (found != it->end()) return found->second;
    }
    // グローバル変数・ハードウェア変数を探す
    const auto found = this->symbols_.find(name);
    if (found != this->symbols_.end()) return found->second;
    return nullptr;
}
