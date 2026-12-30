// SPDX-License-Identifier: MIT
//
// test_a830_mps_dag.cpp -- Host Linux ASan/UBSan tests for a830_mps_dag.hpp
// using a real captured iOS 26 MPSGraph Conv2D DAGS script plus edge/error cases.

#include "a830_mps_dag.hpp"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

static const char *kRealMpsConv2dDag = R"(
DAGS {
prefixPrimary_f {
ALWAYS_INLINE;
NODE(Node_0) : FUNCTION(setupCoordSizeSrc0), INPUT(0), INPUT(1), INPUT(2), INPUT(3);
NODE(Node_1) : FUNCTION(read_0_268435488__f), INPUT(0), INPUT(1), NODE(Node_0);
OUTPUT(Node_value) : FUNCTION(extractValue_f), NODE(Node_1);
}
prefixSecondary_f {
ALWAYS_INLINE;
NODE(Node_0) : FUNCTION(setupCoordSizeSrc1), INPUT(0), INPUT(1), INPUT(2), INPUT(3);
NODE(Node_2) : FUNCTION(read_1_268435488__f), INPUT(0), INPUT(1), NODE(Node_0);
OUTPUT(Node_value) : FUNCTION(extractValue_f), NODE(Node_2);
}
postfixPrimary_f {
ALWAYS_INLINE;
NODE(Node_0) : FUNCTION(setupCoordSizeDst0_f), INPUT(0), INPUT(1), INPUT(2), INPUT(3), INPUT(4);
NODE(Node_1) : FUNCTION(extractCoordSize_f), NODE(Node_0);
NODE(Node_value) : FUNCTION(extractValueCoord_f), NODE(Node_0);
NODE(write_2_268435488__f) : FUNCTION(write_2_268435488__f), INPUT(0), INPUT(1), NODE(Node_value);
}
postfixPrimaryAccumulate_f {
ALWAYS_INLINE;
NODE(Node_0) : FUNCTION(setupCoordSizeDst0_f), INPUT(0), INPUT(1), INPUT(2), INPUT(3), INPUT(4);
NODE(Node_1) : FUNCTION(extractCoordSize_f), NODE(Node_0);
NODE(Node_value) : FUNCTION(extractValueCoord_f), NODE(Node_0);
NODE(accum_2_268435488__f) : FUNCTION(accum_2_268435488__f), INPUT(0), INPUT(1), NODE(Node_value);
}
middlefixPrimary_f {
ALWAYS_INLINE;
NODE(Node_0) : FUNCTION(setupCoordSizeDst0_f), INPUT(0), INPUT(1), INPUT(2), INPUT(3), INPUT(4);
NODE(Node_1) : FUNCTION(extractCoordSize_f), NODE(Node_0);
NODE(Node_value) : FUNCTION(extractValueCoord_f), NODE(Node_0);
OUTPUT(Node_ret) : FUNCTION(extractValueCoord_f), NODE(Node_value);
}
}
)";

int main() {
    // 1. Real captured iOS 26 MPSGraph Conv2D DAG script (5 graphs)
    {
        std::vector<a830::A830MpsDagGraph> graphs;
        std::string err;
        assert(a830::parseMpsDag(kRealMpsConv2dDag, graphs, err));
        assert(err.empty());
        assert(graphs.size() == 5u);

        // prefixPrimary_f: explicit OUTPUT at index 2
        const auto &g0 = graphs[0];
        assert(g0.name == "prefixPrimary_f");
        assert(g0.alwaysInline);
        assert(g0.hasExplicitOutput);
        assert(g0.outputNodeIndex == 2u);
        assert(g0.nodes.size() == 3u);
        assert(g0.nodes[0].calleeName == "setupCoordSizeSrc0" && g0.nodes[0].args.size() == 4u);
        assert(g0.nodes[0].args[3].isInput && g0.nodes[0].args[3].index == 3u);
        assert(g0.nodes[1].calleeName == "read_0_268435488__f" && g0.nodes[1].args.size() == 3u);
        assert(!g0.nodes[1].args[2].isInput && g0.nodes[1].args[2].index == 0u);
        assert(g0.nodes[2].calleeName == "extractValue_f" && g0.nodes[2].isOutput);
        assert(!g0.nodes[2].args[0].isInput && g0.nodes[2].args[0].index == 1u);

        // postfixPrimary_f: void graph (no OUTPUT), defaults outputNodeIndex to terminal write node (3)
        const auto &g2 = graphs[2];
        assert(g2.name == "postfixPrimary_f");
        assert(!g2.hasExplicitOutput);
        assert(g2.outputNodeIndex == 3u);
        assert(g2.nodes.size() == 4u);
        assert(g2.nodes[3].calleeName == "write_2_268435488__f");
        assert(g2.nodes[3].args.size() == 3u);
        assert(g2.nodes[3].args[0].isInput && g2.nodes[3].args[0].index == 0u);
        assert(g2.nodes[3].args[1].isInput && g2.nodes[3].args[1].index == 1u);
        assert(!g2.nodes[3].args[2].isInput && g2.nodes[3].args[2].index == 2u);
    }

    // 2. Standalone OUTPUT(Node_0); + 0-arg FUNCTION + comments + unwrapped block
    {
        const char *script = R"(
            // leading comment
            zero_arg_graph {
                /* block comment */
                NODE(n0) : FUNCTION(make_const);
                NODE(n1) : FUNCTION(scale_val), NODE(n0), INPUT(0);
                OUTPUT(n1);
            }
        )";
        std::vector<a830::A830MpsDagGraph> graphs;
        std::string err;
        assert(a830::parseMpsDag(script, graphs, err));
        assert(graphs.size() == 1u);
        assert(graphs[0].name == "zero_arg_graph");
        assert(graphs[0].hasExplicitOutput && graphs[0].outputNodeIndex == 1u);
        assert(graphs[0].nodes[0].args.empty());
        assert(graphs[0].nodes[1].args.size() == 2u);
    }

    // 3. Error cases: unresolved node, cycle, duplicate node, empty input
    {
        std::vector<a830::A830MpsDagGraph> graphs;
        std::string err;
        assert(!a830::parseMpsDag("", graphs, err) && !err.empty());
        assert(!a830::parseMpsDag("DAGS { g { NODE(a) : FUNCTION(f), NODE(missing); } }", graphs, err));
        assert(!a830::parseMpsDag("DAGS { g { NODE(a) : FUNCTION(f), NODE(b); NODE(b) : FUNCTION(h), NODE(a); } }", graphs, err));
        assert(!a830::parseMpsDag("DAGS { g { NODE(a) : FUNCTION(f); NODE(a) : FUNCTION(h); } }", graphs, err));
    }

    std::printf("test_a830_mps_dag: ALL PASSED!\n");
    return 0;
}
