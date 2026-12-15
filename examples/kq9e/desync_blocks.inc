// Candidate blocks from synchronized-play runs: 256-byte blocks of main RAM (from 0x02000000). {first block, count}.
// Region-specific language text/UI blocks and shared block 8489 are excluded in desync_blocks.hpp.
// See docs/NETPLAY.md (desync check); the original 523-block list excludes BG buffers 5136..5389 and the
// per-console BG metatile-to-VRAM presentation map 5519..5550, blanked by fn_main_0204cdd8 using local player AID.
{4152, 1}, {4455, 1}, {4516, 1}, {4727, 1}, {4760, 1}, {4808, 1}, {4811, 1}, {4813, 4}, {4826, 1}, {4837, 3}, {4865,
4}, {4870, 9}, {4936, 4}, {4943, 1}, {4945, 9}, {4962, 1}, {4969, 2}, {4999, 64}, {5391, 7}, {5400, 31},
{5455, 7}, {5463, 41}, {5551, 71}, {5623, 174}, {5799, 73}, {5880, 1}, {5916, 1}, {5986, 2}, {5990, 1}, {6012, 1},
{6051, 1}, {6106, 1}, {6114, 1}, {8489, 1}
