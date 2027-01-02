// SPDX-License-Identifier: MIT
//
// a830_mps_dag.hpp -- Pure C++20 parser for Apple MetalPerformanceShaders
// MPSKernelDAG `DAGS { ... }` stitch scripts passed to
// -[MTLDevice newLibraryWithDAG:functions:error:].
//
// Header-only so both iOS arm64e A830DirectMetal.mm and Host Linux ASan/UBSan
// unit tests exercise the exact same parser.

#ifndef A830_MPS_DAG_HPP
#define A830_MPS_DAG_HPP

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace a830 {

struct A830MpsDagArg {
    bool     isInput = false; // true = INPUT(index), false = NODE(nodeIndex)
    uint32_t index   = 0u;
};

struct A830MpsDagNode {
    std::string                id;
    std::string                calleeName;
    std::vector<A830MpsDagArg> args;
    bool                       isOutput = false;
};

struct A830MpsDagGraph {
    std::string                 name;
    std::vector<A830MpsDagNode> nodes;
    uint32_t                    outputNodeIndex   = 0u;
    bool                        hasExplicitOutput = false;
    bool                        alwaysInline      = false;
};

namespace detail {

class MpsDagParser {
public:
    explicit MpsDagParser(const std::string &src) : s_(src) {}

    bool parse(std::vector<A830MpsDagGraph> &out, std::string &err) {
        out.clear();
        err.clear();
        skipWsAndComments();
        if (eof()) {
            err = "empty MPS DAG script";
            return false;
        }

        // Optional outer `DAGS { ... }` wrapper.
        bool wrapped = false;
        const size_t saved = pos_;
        std::string head;
        if (readIdent(head) && head == "DAGS") {
            skipWsAndComments();
            if (consumeChar('{')) {
                wrapped = true;
            } else {
                pos_ = saved;
            }
        } else {
            pos_ = saved;
        }

        while (true) {
            skipWsAndComments();
            if (eof()) {
                if (wrapped) {
                    err = "unterminated DAGS { ... } block";
                    return false;
                }
                break;
            }
            if (wrapped && peekChar() == '}') {
                ++pos_;
                skipWsAndComments();
                break;
            }
            A830MpsDagGraph g{};
            if (!parseGraph(g, err)) {
                return false;
            }
            out.push_back(std::move(g));
        }

        if (out.empty()) {
            err = "no graphs found in MPS DAG script";
            return false;
        }
        return true;
    }

private:
    const std::string &s_;
    size_t             pos_ = 0u;

    bool eof() const { return pos_ >= s_.size(); }
    char peekChar() const { return eof() ? '\0' : s_[pos_]; }

    static bool isIdentChar(char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '_' || c == '$' || c == '.' || c == '-' || c == ':';
    }

    static bool isGraphNameChar(char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '_' || c == '$' || c == '.' || c == '-';
    }

    void skipWsAndComments() {
        while (!eof()) {
            const char c = s_[pos_];
            if (std::isspace(static_cast<unsigned char>(c))) {
                ++pos_;
            } else if (c == '/' && pos_ + 1u < s_.size() && s_[pos_ + 1u] == '/') {
                pos_ += 2u;
                while (!eof() && s_[pos_] != '\n') ++pos_;
            } else if (c == '/' && pos_ + 1u < s_.size() && s_[pos_ + 1u] == '*') {
                pos_ += 2u;
                while (pos_ + 1u < s_.size() && !(s_[pos_] == '*' && s_[pos_ + 1u] == '/')) ++pos_;
                if (pos_ + 1u < s_.size()) pos_ += 2u;
                else pos_ = s_.size();
            } else {
                break;
            }
        }
    }

    bool consumeChar(char want) {
        skipWsAndComments();
        if (!eof() && s_[pos_] == want) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool readIdent(std::string &out, bool allowColon = false) {
        skipWsAndComments();
        const size_t start = pos_;
        while (!eof()) {
            const char c = s_[pos_];
            if (allowColon ? isIdentChar(c) : isGraphNameChar(c)) {
                ++pos_;
            } else {
                break;
            }
        }
        if (pos_ == start) return false;
        out.assign(s_, start, pos_ - start);
        return true;
    }

    bool readParenAtom(std::string &out) {
        if (!consumeChar('(')) return false;
        skipWsAndComments();
        const size_t start = pos_;
        int depth = 1;
        while (!eof() && depth > 0) {
            const char c = s_[pos_];
            if (c == '(') ++depth;
            else if (c == ')') {
                --depth;
                if (depth == 0) break;
            }
            ++pos_;
        }
        if (depth != 0) return false;
        size_t end = pos_;
        while (end > start && std::isspace(static_cast<unsigned char>(s_[end - 1u]))) --end;
        out.assign(s_, start, end - start);
        ++pos_; // consume ')'
        return !out.empty();
    }

    bool parseU32(const std::string &tok, uint32_t &out) {
        if (tok.empty()) return false;
        uint64_t v = 0u;
        for (char c : tok) {
            if (c < '0' || c > '9') return false;
            v = v * 10u + static_cast<uint64_t>(c - '0');
            if (v > 0xFFFFFFFFULL) return false;
        }
        out = static_cast<uint32_t>(v);
        return true;
    }

    bool parseGraph(A830MpsDagGraph &g, std::string &err) {
        if (!readIdent(g.name, false)) {
            err = "expected graph name in MPS DAG";
            return false;
        }
        if (!consumeChar('{')) {
            err = "expected '{' after graph name '" + g.name + "'";
            return false;
        }

        struct PendingArg {
            bool        isInput = false;
            uint32_t    inputIdx = 0u;
            std::string nodeRef;
        };
        std::vector<std::vector<PendingArg>> pendingArgs;
        std::unordered_map<std::string, uint32_t> idToIndex;
        std::string explicitOutputRef;

        while (true) {
            skipWsAndComments();
            if (eof()) {
                err = "unterminated graph '" + g.name + "'";
                return false;
            }
            if (peekChar() == '}') {
                ++pos_;
                break;
            }
            std::string kw;
            if (!readIdent(kw, false)) {
                err = "unexpected token in graph '" + g.name + "'";
                return false;
            }
            if (kw == "ALWAYS_INLINE" || kw == "NEVER_INLINE" || kw == "NO_INLINE") {
                if (kw == "ALWAYS_INLINE") g.alwaysInline = true;
                if (!consumeChar(';')) {
                    err = "expected ';' after " + kw + " in graph '" + g.name + "'";
                    return false;
                }
                continue;
            }
            if (kw != "NODE" && kw != "OUTPUT") {
                err = "unsupported DAG statement '" + kw + "' in graph '" + g.name + "'";
                return false;
            }

            const bool isOutStmt = (kw == "OUTPUT");
            std::string nodeId;
            if (!readParenAtom(nodeId)) {
                err = "expected (" + kw + "_id) in graph '" + g.name + "'";
                return false;
            }

            // Form 1: standalone `OUTPUT(Node_x);` referencing an existing node.
            if (isOutStmt && consumeChar(';')) {
                explicitOutputRef = nodeId;
                g.hasExplicitOutput = true;
                continue;
            }

            // Form 2: `NODE(id) : FUNCTION(callee)[, INPUT(i) | NODE(ref)]*;`
            //      or `OUTPUT(id) : FUNCTION(callee)[, INPUT(i) | NODE(ref)]*;`
            if (!consumeChar(':')) {
                err = "expected ':' after " + kw + "(" + nodeId + ") in graph '" + g.name + "'";
                return false;
            }
            std::string fnKw;
            if (!readIdent(fnKw, false) || fnKw != "FUNCTION") {
                err = "expected FUNCTION(...) for node '" + nodeId + "' in graph '" + g.name + "'";
                return false;
            }
            std::string calleeName;
            if (!readParenAtom(calleeName)) {
                err = "expected callee name in FUNCTION(...) for node '" + nodeId + "' in graph '" + g.name + "'";
                return false;
            }

            std::vector<PendingArg> pargs;
            while (consumeChar(',')) {
                std::string akw;
                if (!readIdent(akw, false)) {
                    err = "expected argument keyword after ',' in node '" + nodeId + "'";
                    return false;
                }
                std::string aval;
                if (!readParenAtom(aval)) {
                    err = "expected argument value for " + akw + "(...) in node '" + nodeId + "'";
                    return false;
                }
                PendingArg pa{};
                if (akw == "INPUT") {
                    pa.isInput = true;
                    if (!parseU32(aval, pa.inputIdx)) {
                        err = "invalid INPUT index '" + aval + "' in node '" + nodeId + "'";
                        return false;
                    }
                } else if (akw == "NODE") {
                    pa.isInput = false;
                    pa.nodeRef = std::move(aval);
                } else {
                    err = "unsupported argument kind '" + akw + "' in node '" + nodeId + "'";
                    return false;
                }
                pargs.push_back(std::move(pa));
            }
            if (!consumeChar(';')) {
                err = "expected ';' at end of node '" + nodeId + "' in graph '" + g.name + "'";
                return false;
            }

            if (idToIndex.count(nodeId)) {
                err = "duplicate node id '" + nodeId + "' in graph '" + g.name + "'";
                return false;
            }
            const uint32_t idx = static_cast<uint32_t>(g.nodes.size());
            idToIndex[nodeId] = idx;
            A830MpsDagNode node{};
            node.id         = std::move(nodeId);
            node.calleeName = std::move(calleeName);
            node.isOutput   = isOutStmt;
            g.nodes.push_back(std::move(node));
            pendingArgs.push_back(std::move(pargs));
            if (isOutStmt) {
                g.outputNodeIndex   = idx;
                g.hasExplicitOutput = true;
            }
        }

        if (g.nodes.empty()) {
            err = "empty node list in graph '" + g.name + "'";
            return false;
        }

        // Resolve node references in pass 2.
        for (size_t i = 0u; i < g.nodes.size(); ++i) {
            auto &dstArgs = g.nodes[i].args;
            dstArgs.reserve(pendingArgs[i].size());
            for (const auto &pa : pendingArgs[i]) {
                if (pa.isInput) {
                    dstArgs.push_back(A830MpsDagArg{ true, pa.inputIdx });
                } else {
                    auto it = idToIndex.find(pa.nodeRef);
                    if (it == idToIndex.end()) {
                        err = "unresolved NODE(" + pa.nodeRef + ") in graph '" + g.name + "'";
                        return false;
                    }
                    dstArgs.push_back(A830MpsDagArg{ false, it->second });
                }
            }
        }

        if (!explicitOutputRef.empty()) {
            auto it = idToIndex.find(explicitOutputRef);
            if (it == idToIndex.end()) {
                err = "unresolved OUTPUT(" + explicitOutputRef + ") in graph '" + g.name + "'";
                return false;
            }
            g.outputNodeIndex = it->second;
            g.nodes[it->second].isOutput = true;
        } else if (!g.hasExplicitOutput) {
            // Void MPS postfix graphs (e.g. postfixPrimary_f) omit OUTPUT(...) and
            // end with the side-effecting store/accumulate node.
            g.outputNodeIndex = static_cast<uint32_t>(g.nodes.size() - 1u);
        }

        // Validate acyclic graph (DFS 3-color check).
        std::vector<uint8_t> color(g.nodes.size(), 0u);
        auto hasCycle = [&](auto &self, uint32_t u) -> bool {
            color[u] = 1u;
            for (const auto &a : g.nodes[u].args) {
                if (a.isInput) continue;
                if (color[a.index] == 1u) return true;
                if (color[a.index] == 0u && self(self, a.index)) return true;
            }
            color[u] = 2u;
            return false;
        };
        for (uint32_t i = 0u; i < g.nodes.size(); ++i) {
            if (color[i] == 0u && hasCycle(hasCycle, i)) {
                err = "cycle detected in MPS DAG graph '" + g.name + "'";
                return false;
            }
        }
        return true;
    }
};

} // namespace detail

inline bool parseMpsDag(const std::string &src,
                        std::vector<A830MpsDagGraph> &outGraphs,
                        std::string &outError) {
    detail::MpsDagParser parser(src);
    return parser.parse(outGraphs, outError);
}

} // namespace a830

#endif // A830_MPS_DAG_HPP
