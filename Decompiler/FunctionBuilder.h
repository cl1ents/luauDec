#pragma once

#include "Decompiler/BytecodeReader.h"
#include "Decompiler/FlowAnalysis.h"
#include "Decompiler/Naming.h"

#include "Luau/Allocator.h"
#include "Luau/Ast.h"

#include <array>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Luau::Decompiler
{

struct DecompileContext
{
    DecompileContext(const Chunk& chunk, Allocator& allocator, std::unordered_set<std::string> globals)
        : chunk(chunk)
        , allocator(allocator)
        , namer(allocator, std::move(globals))
    {
    }

    const Chunk& chunk;
    Allocator& allocator;
    Namer namer;
    // the bytecode carries function names (debug level 1+), so `debug.info(f, "n")` sees how each function was declared
    bool functionNames = false;
    std::vector<std::string> comments;
    // locals captured by reference: the only upvalues that ever change
    std::unordered_set<AstLocal*> assignedUpvalues;
    std::deque<std::vector<AstExprTable::Item>> tableItems;
    std::unordered_map<AstExprTable*, std::vector<AstExprTable::Item>*> tableStorage;
    // DUPTABLE: a template's keys in order, which is the order `pairs` walks them in, and the values it fills in
    std::unordered_map<AstExprTable*, std::vector<std::string>> templateKeys;
    std::unordered_set<AstExpr*> templateValues;
    std::unordered_map<uint32_t, int> timesDecompiled; // by proto id
};

// Reconstructs one function: structured control flow from jumps, expressions from register traffic, locals from def-use webs.
class FunctionBuilder
{
public:
    FunctionBuilder(DecompileContext& ctx, const FunctionProto& proto, std::vector<AstLocal*> upvalues, size_t depth);

    // name the first parameter `self` (set by the parent for closures that look like methods)
    bool selfParameter = false;

    AstStatBlock* buildBody(std::vector<AstLocal*>& params);

private:
    struct Slot
    {
        enum class Kind
        {
            Empty,
            Pending,
            Var,
            Method,
        };

        Kind kind = Kind::Empty;
        AstExpr* expr = nullptr;
        AstLocal* local = nullptr;
        int web = -1;
        uint64_t seq = 0;
        bool truncated = false; // a single value taken from a call or `...`
        bool multret = false;
        int group = -1;
        AstExprTable* table = nullptr;
        size_t tableMark = 0;
        bool methodPure = false;
        bool lateLoad = false; // a local that the compiler loads after the arguments that follow it (see isFastcallArgument)
    };

    struct State
    {
        std::array<Slot, 256> slots;
    };

    struct Group
    {
        AstExpr* expr = nullptr;
        uint8_t first = 0;
        uint8_t count = 0;
    };

    struct LoopContext
    {
        int breakUnit = -1;
        int continueUnit = -1;
        int headerUnit = -1;
        int fallthroughUnit = -1;
        bool usedContinue = false;
        // units of one iteration, from the start of the body to the latch
        uint32_t first = 0;
        uint32_t last = UINT32_MAX;
        LoopContext* outer = nullptr;

        bool contains(uint32_t unit) const
        {
            return unit >= first && unit <= last;
        }
    };

    // A forward jump with no structured equivalent (the O2 inliner turns early returns into them). The jump sets `flag` and
    // leaves the loops around it; everything it skips runs only when the flag is not set.
    struct Goto
    {
        uint32_t target = 0;
        AstLocal* flag = nullptr;
    };

    struct Alternative
    {
        uint32_t begin = 0;
        uint32_t end = 0;
        std::vector<uint32_t> exits;
    };

    struct ChainNode
    {
        uint32_t start;
        AstExpr* cond; // condition under which `taken` is reached
        uint32_t taken;
        uint32_t fall;
    };

    struct PureViolation
    {
    };

    // blocks
    // exits: the units where control goes when the block ends; a jump to one of them skips the rest of the block
    // alternative: the else arm of the `if` whose then arm this block is; a jump to its start from this block runs the
    // else arm instead of the rest of the block
    AstStatBlock* emitBlock(uint32_t begin, uint32_t end, LoopContext& loop, std::vector<uint32_t> exits, Alternative alternative);
    AstStatBlock* emitBlock(uint32_t begin, uint32_t end, LoopContext& loop, std::vector<uint32_t> exits = {});
    std::vector<uint32_t> continuing(uint32_t target, uint32_t end) const;
    void foldMultipleAssignments(std::vector<AstStat*>& body);
    void limitScopes(std::vector<AstStat*>& body);
    void reuseLocals(std::vector<AstStat*>& body);
    void emitRange(uint32_t begin, uint32_t end, LoopContext& loop);
    uint32_t emitLoop(uint32_t unit, uint32_t latch, LoopContext& outer);
    uint32_t emitConditional(uint32_t unit, uint32_t end, LoopContext& loop);
    uint32_t emitNumericFor(uint32_t unit, LoopContext& outer);
    uint32_t numericForLatch(uint32_t unit) const; // the FORNLOOP of the FORNPREP at `unit`, or 0
    uint32_t emitGenericFor(uint32_t unit, LoopContext& outer);
    uint32_t emitJump(uint32_t unit, uint32_t end, LoopContext& loop);
    // whether control that reaches `unit` goes on to `target` through nothing but unconditional jumps
    bool leadsTo(uint32_t unit, uint32_t target) const;
    bool isBreak(uint32_t target, const LoopContext& loop) const;
    bool blockContinuesAt(uint32_t target, uint32_t end) const;
    // the unit a jump to `target` skips to: a jump back to the header of an enclosing loop is a jump to its latch
    uint32_t forwardTarget(uint32_t unit, uint32_t target, const LoopContext& loop) const;
    bool isStructurable(uint32_t unit, uint32_t target) const;
    std::vector<AstStat*> raiseGoto(uint32_t target, const LoopContext& loop);
    void addGoto(std::vector<Goto>& list, const Goto& item) const;
    uint32_t resolveGotos(uint32_t next, uint32_t end, LoopContext& loop, size_t declareAt, bool afterLoop);
    uint32_t emitInstruction(uint32_t insnIndex, int unit);

    // conditions
    std::vector<ChainNode> parseChain(uint32_t unit, uint32_t end, bool pureFirst, uint32_t& exitTrue, uint32_t& exitFalse);
    AstExpr* jumpCondition(const Insn& insn, int unit);
    bool reduceChain(std::vector<ChainNode> nodes, uint32_t exitTrue, uint32_t exitFalse, AstExpr*& reachTrue);
    uint32_t processUntilJump(uint32_t unit, uint32_t end);

    // value regions
    AstExpr* buildRegion(const ValueRegion& region);
    AstExpr* walkValue(uint32_t insn, uint32_t end, uint8_t reg, uint32_t regionBegin);
    AstExpr* regionStatements(const ValueRegion& region);
    AstStatBlock* statementPath(uint32_t begin, uint32_t end, uint8_t reg, uint32_t regionBegin, AstLocal* result);
    void walkStatements(uint32_t insn, uint32_t end, uint8_t reg, uint32_t regionBegin, AstLocal* result);
    AstExpr* makeIfElse(AstExpr* cond, AstExpr* ifTrue, AstExpr* ifFalse);
    // a conditional jump to the next instruction: whether only what evaluating its condition does is left
    bool isEmptyTest(uint32_t insn) const;
    void emitEffects(const Insn& test, int unit);

    // registers
    std::vector<AstExpr*> consume(const std::vector<uint8_t>& regs, int unit, bool lastIsMultiValue);
    AstExpr* consumeOne(uint8_t reg, int unit);
    void define(int unit, uint8_t reg, AstExpr* expr, bool truncated = false, bool multret = false);
    void defineGroup(int unit, uint8_t first, uint8_t count, AstExpr* expr);
    bool mustBeVariable(int web, AstExpr* expr) const;
    uint32_t expressionDepth(AstExpr* expr);
    AstLocal* declareLocal(int web, const std::string& suggestion);
    void materialize(uint8_t reg);
    void flushPending(bool everything);
    void flushSlot(uint8_t reg, bool overwritten);
    void retire(uint8_t reg);
    void hoist(uint32_t begin, uint32_t end);

    // statements
    void emitStatement(AstStat* stat);
    void emitAssign(AstExpr* target, AstExpr* value);
    void storeTable(int unit, uint8_t tableReg, AstExpr* table, AstExpr* key, AstExpr* value, const char* field);
    // whether a declaration that names `func` after `name` (`local function name`, `function t.name`, `{name = ...}`) gives it
    // the name it had
    bool keepsName(AstExpr* func, const char* name) const;
    AstStat* declareFunctionLocal(AstLocal* local, AstExprFunction* func);

    // expressions
    AstExpr* constant(uint32_t index);
    AstExpr* power(AstExpr* base, AstExpr* exponent);
    void recordConstant(AstLocal* local, int web, AstExpr* value);
    // selfLocal: the variable a recursive closure refers to itself by; selfDeclared: it is new (else it already existed)
    AstExpr* closure(uint32_t insnIndex, const FunctionProto& child, uint32_t& next, uint8_t target, AstLocal*& selfLocal, bool& selfDeclared);
    AstExpr* field(AstExpr* object, const std::string& name);
    AstExpr* importExpr(uint32_t aux);
    const std::string& constantString(uint32_t index);
    bool isPure(AstExpr* expr) const;
    uint32_t emitUnit(uint32_t unit, uint32_t end, LoopContext& loop);
    AstStat* sharedReturn(uint32_t target);
    AstStat* unstructuredJump(uint32_t target);
    bool looksLikeMethod(const FunctionProto& child, uint32_t next, uint8_t target) const;
    bool isFastcallArgument(uint32_t insn) const;
    // within one expression, global library paths may be read out of order: builtin calls load them after their arguments
    bool isMovable(AstExpr* expr) const;

    template<typename T, typename... Args>
    T* make(Args&&... args)
    {
        return ctx.allocator.alloc<T>(std::forward<Args>(args)...);
    }

    template<typename T>
    AstArray<T> array(const std::vector<T>& items)
    {
        AstArray<T> result;
        result.size = items.size();
        result.data = items.empty() ? nullptr : static_cast<T*>(ctx.allocator.allocate(sizeof(T) * items.size()));
        for (size_t i = 0; i < items.size(); ++i)
            new (result.data + i) T(items[i]);
        return result;
    }

    AstName name(const std::string& text);

    DecompileContext& ctx;
    const FunctionProto& proto;
    FlowAnalysis flow;
    std::vector<AstLocal*> upvalues;
    size_t depth;

    State state;
    uint64_t nextSeq = 1;
    std::vector<Group> groups;
    std::vector<AstLocal*> webLocals;
    std::unordered_map<AstExpr*, uint32_t> expressionDepths;
    // locals that a call can assign: upvalues and locals captured by reference
    std::unordered_set<AstLocal*> sharedLocals;
    std::unordered_map<AstLocal*, double> constantLocals; // never assigned after their declaration: the compiler folds them

    std::vector<std::vector<AstStat*>*> blocks;
    std::vector<uint32_t> exits;                     // of the block being emitted (see emitBlock)
    Alternative alternative;                         // of the block being emitted (see emitBlock)
    size_t statementCount = 0;
    int pureDepth = 0;
    int regionDepth = 0;
    std::unordered_map<AstExpr*, int> regionConsumed;
    uint64_t regionSeqStart = 0;

    std::vector<std::vector<uint32_t>> backJumps;
    // (header, latch) units of every loop; only the header can be entered from outside
    std::vector<std::pair<uint32_t, uint32_t>> loopRanges;

    std::vector<Goto> gotos;                             // raised in the current block, target not reached yet
    std::unordered_map<uint32_t, AstLocal*> gotoFlags;   // by target, until the target is reached
    size_t functionScope = 0;
};

} // namespace Luau::Decompiler
