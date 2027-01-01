#include "mp3.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <numbers>

namespace qilin::audio {
namespace {

// ------------------------------------------------------------ the standard's tables
// Table 3-B.7: the Huffman codes and their lengths, by the first value and then the second. 14 and 4 don't exist;
// 17 to 23 and 25 to 31 are 16 and 24 with other numbers of bits for what is over 15.
constexpr uint16_t kCode1[] = {
    1, 1, 1, 0};
constexpr uint8_t kLength1[] = {
    1, 3, 2, 3};
constexpr uint16_t kCode2[] = {
    1, 2, 1, 3, 1, 1, 3, 2, 0};
constexpr uint8_t kLength2[] = {
    1, 3, 6, 3, 3, 5, 5, 5, 6};
constexpr uint16_t kCode3[] = {
    3, 2, 1, 1, 1, 1, 3, 2, 0};
constexpr uint8_t kLength3[] = {
    2, 2, 6, 3, 2, 5, 5, 5, 6};
constexpr uint16_t kCode5[] = {
    1, 2, 6, 5, 3, 1, 4, 4, 7, 5, 7, 1, 6, 1, 1, 0};
constexpr uint8_t kLength5[] = {
    1, 3, 6, 7, 3, 3, 6, 7, 6, 6, 7, 8, 7, 6, 7, 8};
constexpr uint16_t kCode6[] = {
    7, 3, 5, 1, 6, 2, 3, 2, 5, 4, 4, 1, 3, 3, 2, 0};
constexpr uint8_t kLength6[] = {
    3, 3, 5, 7, 3, 2, 4, 5, 4, 4, 5, 6, 6, 5, 6, 7};
constexpr uint16_t kCode7[] = {
    1, 2, 10, 19, 16, 10, 3, 3, 7, 10, 5, 3, 11, 4, 13, 17, 8, 4, 12, 11, 18, 15, 11, 2, 7, 6, 9, 14, 3, 1, 6, 4, 5, 3,
    2, 0};
constexpr uint8_t kLength7[] = {
    1, 3, 6, 8, 8, 9, 3, 4, 6, 7, 7, 8, 6, 5, 7, 8, 8, 9, 7, 7, 8, 9, 9, 9, 7, 7, 8, 9, 9, 10, 8, 8, 9, 10, 10, 10};
constexpr uint16_t kCode8[] = {
    3, 4, 6, 18, 12, 5, 5, 1, 2, 16, 9, 3, 7, 3, 5, 14, 7, 3, 19, 17, 15, 13, 10, 4, 13, 5, 8, 11, 5, 1, 12, 4, 4, 1, 1,
    0};
constexpr uint8_t kLength8[] = {
    2, 3, 6, 8, 8, 9, 3, 2, 4, 8, 8, 8, 6, 4, 6, 8, 8, 9, 8, 8, 8, 9, 9, 10, 8, 7, 8, 9, 10, 10, 9, 8, 9, 9, 11, 11};
constexpr uint16_t kCode9[] = {
    7, 5, 9, 14, 15, 7, 6, 4, 5, 5, 6, 7, 7, 6, 8, 8, 8, 5, 15, 6, 9, 10, 5, 1, 11, 7, 9, 6, 4, 1, 14, 4, 6, 2, 6, 0};
constexpr uint8_t kLength9[] = {
    3, 3, 5, 6, 8, 9, 3, 3, 4, 5, 6, 8, 4, 4, 5, 6, 7, 8, 6, 5, 6, 7, 7, 8, 7, 6, 7, 7, 8, 9, 8, 7, 8, 8, 9, 9};
constexpr uint16_t kCode10[] = {
    1, 2, 10, 23, 35, 30, 12, 17, 3, 3, 8, 12, 18, 21, 12, 7, 11, 9, 15, 21, 32, 40, 19, 6, 14, 13, 22, 34, 46, 23, 18,
    7, 20, 19, 33, 47, 27, 22, 9, 3, 31, 22, 41, 26, 21, 20, 5, 3, 14, 13, 10, 11, 16, 6, 5, 1, 9, 8, 7, 8, 4, 4, 2, 0};
constexpr uint8_t kLength10[] = {
    1, 3, 6, 8, 9, 9, 9, 10, 3, 4, 6, 7, 8, 9, 8, 8, 6, 6, 7, 8, 9, 10, 9, 9, 7, 7, 8, 9, 10, 10, 9, 10, 8, 8, 9, 10,
    10, 10, 10, 10, 9, 9, 10, 10, 11, 11, 10, 11, 8, 8, 9, 10, 10, 10, 11, 11, 9, 8, 9, 10, 10, 11, 11, 11};
constexpr uint16_t kCode11[] = {
    3, 4, 10, 24, 34, 33, 21, 15, 5, 3, 4, 10, 32, 17, 11, 10, 11, 7, 13, 18, 30, 31, 20, 5, 25, 11, 19, 59, 27, 18, 12,
    5, 35, 33, 31, 58, 30, 16, 7, 5, 28, 26, 32, 19, 17, 15, 8, 14, 14, 12, 9, 13, 14, 9, 4, 1, 11, 4, 6, 6, 6, 3, 2,
    0};
constexpr uint8_t kLength11[] = {
    2, 3, 5, 7, 8, 9, 8, 9, 3, 3, 4, 6, 8, 8, 7, 8, 5, 5, 6, 7, 8, 9, 8, 8, 7, 6, 7, 9, 8, 10, 8, 9, 8, 8, 8, 9, 9, 10,
    9, 10, 8, 8, 9, 10, 10, 11, 10, 11, 8, 7, 7, 8, 9, 10, 10, 10, 8, 7, 8, 9, 10, 10, 10, 10};
constexpr uint16_t kCode12[] = {
    9, 6, 16, 33, 41, 39, 38, 26, 7, 5, 6, 9, 23, 16, 26, 11, 17, 7, 11, 14, 21, 30, 10, 7, 17, 10, 15, 12, 18, 28, 14,
    5, 32, 13, 22, 19, 18, 16, 9, 5, 40, 17, 31, 29, 17, 13, 4, 2, 27, 12, 11, 15, 10, 7, 4, 1, 27, 12, 8, 12, 6, 3, 1,
    0};
constexpr uint8_t kLength12[] = {
    4, 3, 5, 7, 8, 9, 9, 9, 3, 3, 4, 5, 7, 7, 8, 8, 5, 4, 5, 6, 7, 8, 7, 8, 6, 5, 6, 6, 7, 8, 8, 8, 7, 6, 7, 7, 8, 8, 8,
    9, 8, 7, 8, 8, 8, 9, 8, 9, 8, 7, 7, 8, 8, 9, 9, 10, 9, 8, 8, 9, 9, 9, 9, 10};
constexpr uint16_t kCode13[] = {
    1, 5, 14, 21, 34, 51, 46, 71, 42, 52, 68, 52, 67, 44, 43, 19, 3, 4, 12, 19, 31, 26, 44, 33, 31, 24, 32, 24, 31, 35,
    22, 14, 15, 13, 23, 36, 59, 49, 77, 65, 29, 40, 30, 40, 27, 33, 42, 16, 22, 20, 37, 61, 56, 79, 73, 64, 43, 76, 56,
    37, 26, 31, 25, 14, 35, 16, 60, 57, 97, 75, 114, 91, 54, 73, 55, 41, 48, 53, 23, 24, 58, 27, 50, 96, 76, 70, 93, 84,
    77, 58, 79, 29, 74, 49, 41, 17, 47, 45, 78, 74, 115, 94, 90, 79, 69, 83, 71, 50, 59, 38, 36, 15, 72, 34, 56, 95, 92,
    85, 91, 90, 86, 73, 77, 65, 51, 44, 43, 42, 43, 20, 30, 44, 55, 78, 72, 87, 78, 61, 46, 54, 37, 30, 20, 16, 53, 25,
    41, 37, 44, 59, 54, 81, 66, 76, 57, 54, 37, 18, 39, 11, 35, 33, 31, 57, 42, 82, 72, 80, 47, 58, 55, 21, 22, 26, 38,
    22, 53, 25, 23, 38, 70, 60, 51, 36, 55, 26, 34, 23, 27, 14, 9, 7, 34, 32, 28, 39, 49, 75, 30, 52, 48, 40, 52, 28,
    18, 17, 9, 5, 45, 21, 34, 64, 56, 50, 49, 45, 31, 19, 12, 15, 10, 7, 6, 3, 48, 23, 20, 39, 36, 35, 53, 21, 16, 23,
    13, 10, 6, 1, 4, 2, 16, 15, 17, 27, 25, 20, 29, 11, 17, 12, 16, 8, 1, 1, 0, 1};
constexpr uint8_t kLength13[] = {
    1, 4, 6, 7, 8, 9, 9, 10, 9, 10, 11, 11, 12, 12, 13, 13, 3, 4, 6, 7, 8, 8, 9, 9, 9, 9, 10, 10, 11, 12, 12, 12, 6, 6,
    7, 8, 9, 9, 10, 10, 9, 10, 10, 11, 11, 12, 13, 13, 7, 7, 8, 9, 9, 10, 10, 10, 10, 11, 11, 11, 11, 12, 13, 13, 8, 7,
    9, 9, 10, 10, 11, 11, 10, 11, 11, 12, 12, 13, 13, 14, 9, 8, 9, 10, 10, 10, 11, 11, 11, 11, 12, 11, 13, 13, 14, 14,
    9, 9, 10, 10, 11, 11, 11, 11, 11, 12, 12, 12, 13, 13, 14, 14, 10, 9, 10, 11, 11, 11, 12, 12, 12, 12, 13, 13, 13, 14,
    16, 16, 9, 8, 9, 10, 10, 11, 11, 12, 12, 12, 12, 13, 13, 14, 15, 15, 10, 9, 10, 10, 11, 11, 11, 13, 12, 13, 13, 14,
    14, 14, 16, 15, 10, 10, 10, 11, 11, 12, 12, 13, 12, 13, 14, 13, 14, 15, 16, 17, 11, 10, 10, 11, 12, 12, 12, 12, 13,
    13, 13, 14, 15, 15, 15, 16, 11, 11, 11, 12, 12, 13, 12, 13, 14, 14, 15, 15, 15, 16, 16, 16, 12, 11, 12, 13, 13, 13,
    14, 14, 14, 14, 14, 15, 16, 15, 16, 16, 13, 12, 12, 13, 13, 13, 15, 14, 14, 17, 15, 15, 15, 17, 16, 16, 12, 12, 13,
    14, 14, 14, 15, 14, 15, 15, 16, 16, 19, 18, 19, 16};
constexpr uint16_t kCode15[] = {
    7, 12, 18, 53, 47, 76, 124, 108, 89, 123, 108, 119, 107, 81, 122, 63, 13, 5, 16, 27, 46, 36, 61, 51, 42, 70, 52, 83,
    65, 41, 59, 36, 19, 17, 15, 24, 41, 34, 59, 48, 40, 64, 50, 78, 62, 80, 56, 33, 29, 28, 25, 43, 39, 63, 55, 93, 76,
    59, 93, 72, 54, 75, 50, 29, 52, 22, 42, 40, 67, 57, 95, 79, 72, 57, 89, 69, 49, 66, 46, 27, 77, 37, 35, 66, 58, 52,
    91, 74, 62, 48, 79, 63, 90, 62, 40, 38, 125, 32, 60, 56, 50, 92, 78, 65, 55, 87, 71, 51, 73, 51, 70, 30, 109, 53,
    49, 94, 88, 75, 66, 122, 91, 73, 56, 42, 64, 44, 21, 25, 90, 43, 41, 77, 73, 63, 56, 92, 77, 66, 47, 67, 48, 53, 36,
    20, 71, 34, 67, 60, 58, 49, 88, 76, 67, 106, 71, 54, 38, 39, 23, 15, 109, 53, 51, 47, 90, 82, 58, 57, 48, 72, 57,
    41, 23, 27, 62, 9, 86, 42, 40, 37, 70, 64, 52, 43, 70, 55, 42, 25, 29, 18, 11, 11, 118, 68, 30, 55, 50, 46, 74, 65,
    49, 39, 24, 16, 22, 13, 14, 7, 91, 44, 39, 38, 34, 63, 52, 45, 31, 52, 28, 19, 14, 8, 9, 3, 123, 60, 58, 53, 47, 43,
    32, 22, 37, 24, 17, 12, 15, 10, 2, 1, 71, 37, 34, 30, 28, 20, 17, 26, 21, 16, 10, 6, 8, 6, 2, 0};
constexpr uint8_t kLength15[] = {
    3, 4, 5, 7, 7, 8, 9, 9, 9, 10, 10, 11, 11, 11, 12, 13, 4, 3, 5, 6, 7, 7, 8, 8, 8, 9, 9, 10, 10, 10, 11, 11, 5, 5, 5,
    6, 7, 7, 8, 8, 8, 9, 9, 10, 10, 11, 11, 11, 6, 6, 6, 7, 7, 8, 8, 9, 9, 9, 10, 10, 10, 11, 11, 11, 7, 6, 7, 7, 8, 8,
    9, 9, 9, 9, 10, 10, 10, 11, 11, 11, 8, 7, 7, 8, 8, 8, 9, 9, 9, 9, 10, 10, 11, 11, 11, 12, 9, 7, 8, 8, 8, 9, 9, 9, 9,
    10, 10, 10, 11, 11, 12, 12, 9, 8, 8, 9, 9, 9, 9, 10, 10, 10, 10, 10, 11, 11, 11, 12, 9, 8, 8, 9, 9, 9, 9, 10, 10,
    10, 10, 11, 11, 12, 12, 12, 9, 8, 9, 9, 9, 9, 10, 10, 10, 11, 11, 11, 11, 12, 12, 12, 10, 9, 9, 9, 10, 10, 10, 10,
    10, 11, 11, 11, 11, 12, 13, 12, 10, 9, 9, 9, 10, 10, 10, 10, 11, 11, 11, 11, 12, 12, 12, 13, 11, 10, 9, 10, 10, 10,
    11, 11, 11, 11, 11, 11, 12, 12, 13, 13, 11, 10, 10, 10, 10, 11, 11, 11, 11, 12, 12, 12, 12, 12, 13, 13, 12, 11, 11,
    11, 11, 11, 11, 11, 12, 12, 12, 12, 13, 13, 12, 13, 12, 11, 11, 11, 11, 11, 11, 12, 12, 12, 12, 12, 13, 13, 13, 13};
constexpr uint16_t kCode16[] = {
    1, 5, 14, 44, 74, 63, 110, 93, 172, 149, 138, 242, 225, 195, 376, 17, 3, 4, 12, 20, 35, 62, 53, 47, 83, 75, 68, 119,
    201, 107, 207, 9, 15, 13, 23, 38, 67, 58, 103, 90, 161, 72, 127, 117, 110, 209, 206, 16, 45, 21, 39, 69, 64, 114,
    99, 87, 158, 140, 252, 212, 199, 387, 365, 26, 75, 36, 68, 65, 115, 101, 179, 164, 155, 264, 246, 226, 395, 382,
    362, 9, 66, 30, 59, 56, 102, 185, 173, 265, 142, 253, 232, 400, 388, 378, 445, 16, 111, 54, 52, 100, 184, 178, 160,
    133, 257, 244, 228, 217, 385, 366, 715, 10, 98, 48, 91, 88, 165, 157, 148, 261, 248, 407, 397, 372, 380, 889, 884,
    8, 85, 84, 81, 159, 156, 143, 260, 249, 427, 401, 392, 383, 727, 713, 708, 7, 154, 76, 73, 141, 131, 256, 245, 426,
    406, 394, 384, 735, 359, 710, 352, 11, 139, 129, 67, 125, 247, 233, 229, 219, 393, 743, 737, 720, 885, 882, 439, 4,
    243, 120, 118, 115, 227, 223, 396, 746, 742, 736, 721, 712, 706, 223, 436, 6, 202, 224, 222, 218, 216, 389, 386,
    381, 364, 888, 443, 707, 440, 437, 1728, 4, 747, 211, 210, 208, 370, 379, 734, 723, 714, 1735, 883, 877, 876, 3459,
    865, 2, 377, 369, 102, 187, 726, 722, 358, 711, 709, 866, 1734, 871, 3458, 870, 434, 0, 12, 10, 7, 11, 10, 17, 11,
    9, 13, 12, 10, 7, 5, 3, 1, 3};
constexpr uint8_t kLength16[] = {
    1, 4, 6, 8, 9, 9, 10, 10, 11, 11, 11, 12, 12, 12, 13, 9, 3, 4, 6, 7, 8, 9, 9, 9, 10, 10, 10, 11, 12, 11, 12, 8, 6,
    6, 7, 8, 9, 9, 10, 10, 11, 10, 11, 11, 11, 12, 12, 9, 8, 7, 8, 9, 9, 10, 10, 10, 11, 11, 12, 12, 12, 13, 13, 10, 9,
    8, 9, 9, 10, 10, 11, 11, 11, 12, 12, 12, 13, 13, 13, 9, 9, 8, 9, 9, 10, 11, 11, 12, 11, 12, 12, 13, 13, 13, 14, 10,
    10, 9, 9, 10, 11, 11, 11, 11, 12, 12, 12, 12, 13, 13, 14, 10, 10, 9, 10, 10, 11, 11, 11, 12, 12, 13, 13, 13, 13, 15,
    15, 10, 10, 10, 10, 11, 11, 11, 12, 12, 13, 13, 13, 13, 14, 14, 14, 10, 11, 10, 10, 11, 11, 12, 12, 13, 13, 13, 13,
    14, 13, 14, 13, 11, 11, 11, 10, 11, 12, 12, 12, 12, 13, 14, 14, 14, 15, 15, 14, 10, 12, 11, 11, 11, 12, 12, 13, 14,
    14, 14, 14, 14, 14, 13, 14, 11, 12, 12, 12, 12, 12, 13, 13, 13, 13, 15, 14, 14, 14, 14, 16, 11, 14, 12, 12, 12, 13,
    13, 14, 14, 14, 16, 15, 15, 15, 17, 15, 11, 13, 13, 11, 12, 14, 14, 13, 14, 14, 15, 16, 15, 17, 15, 14, 11, 9, 8, 8,
    9, 9, 10, 10, 10, 11, 11, 11, 11, 11, 11, 11, 8};
constexpr uint16_t kCode24[] = {
    15, 13, 46, 80, 146, 262, 248, 434, 426, 669, 653, 649, 621, 517, 1032, 88, 14, 12, 21, 38, 71, 130, 122, 216, 209,
    198, 327, 345, 319, 297, 279, 42, 47, 22, 41, 74, 68, 128, 120, 221, 207, 194, 182, 340, 315, 295, 541, 18, 81, 39,
    75, 70, 134, 125, 116, 220, 204, 190, 178, 325, 311, 293, 271, 16, 147, 72, 69, 135, 127, 118, 112, 210, 200, 188,
    352, 323, 306, 285, 540, 14, 263, 66, 129, 126, 119, 114, 214, 202, 192, 180, 341, 317, 301, 281, 262, 12, 249, 123,
    121, 117, 113, 215, 206, 195, 185, 347, 330, 308, 291, 272, 520, 10, 435, 115, 111, 109, 211, 203, 196, 187, 353,
    332, 313, 298, 283, 531, 381, 17, 427, 212, 208, 205, 201, 193, 186, 177, 169, 320, 303, 286, 268, 514, 377, 16,
    335, 199, 197, 191, 189, 181, 174, 333, 321, 305, 289, 275, 521, 379, 371, 11, 668, 184, 183, 179, 175, 344, 331,
    314, 304, 290, 277, 530, 383, 373, 366, 10, 652, 346, 171, 168, 164, 318, 309, 299, 287, 276, 263, 513, 375, 368,
    362, 6, 648, 322, 316, 312, 307, 302, 292, 284, 269, 261, 512, 376, 370, 364, 359, 4, 620, 300, 296, 294, 288, 282,
    273, 266, 515, 380, 374, 369, 365, 361, 357, 2, 1033, 280, 278, 274, 267, 264, 259, 382, 378, 372, 367, 363, 360,
    358, 356, 0, 43, 20, 19, 17, 15, 13, 11, 9, 7, 6, 4, 7, 5, 3, 1, 3};
constexpr uint8_t kLength24[] = {
    4, 4, 6, 7, 8, 9, 9, 10, 10, 11, 11, 11, 11, 11, 12, 9, 4, 4, 5, 6, 7, 8, 8, 9, 9, 9, 10, 10, 10, 10, 10, 8, 6, 5,
    6, 7, 7, 8, 8, 9, 9, 9, 9, 10, 10, 10, 11, 7, 7, 6, 7, 7, 8, 8, 8, 9, 9, 9, 9, 10, 10, 10, 10, 7, 8, 7, 7, 8, 8, 8,
    8, 9, 9, 9, 10, 10, 10, 10, 11, 7, 9, 7, 8, 8, 8, 8, 9, 9, 9, 9, 10, 10, 10, 10, 10, 7, 9, 8, 8, 8, 8, 9, 9, 9, 9,
    10, 10, 10, 10, 10, 11, 7, 10, 8, 8, 8, 9, 9, 9, 9, 10, 10, 10, 10, 10, 11, 11, 8, 10, 9, 9, 9, 9, 9, 9, 9, 9, 10,
    10, 10, 10, 11, 11, 8, 10, 9, 9, 9, 9, 9, 9, 10, 10, 10, 10, 10, 11, 11, 11, 8, 11, 9, 9, 9, 9, 10, 10, 10, 10, 10,
    10, 11, 11, 11, 11, 8, 11, 10, 9, 9, 9, 10, 10, 10, 10, 10, 10, 11, 11, 11, 11, 8, 11, 10, 10, 10, 10, 10, 10, 10,
    10, 10, 11, 11, 11, 11, 11, 8, 11, 10, 10, 10, 10, 10, 10, 10, 11, 11, 11, 11, 11, 11, 11, 8, 12, 10, 10, 10, 10,
    10, 10, 11, 11, 11, 11, 11, 11, 11, 11, 8, 8, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 8, 8, 8, 8, 4};
constexpr uint16_t kCode32[] = {
    1, 5, 4, 5, 6, 5, 4, 4, 7, 3, 6, 0, 7, 2, 3, 1};
constexpr uint8_t kLength32[] = {
    1, 4, 4, 5, 4, 6, 5, 6, 4, 5, 5, 6, 5, 6, 6, 6};

// Table 3-B.3, its first half and the middle, in 1/65536. The rest mirrors it.
constexpr int32_t kWindow[257] = {
    0, -1, -1, -1, -1, -1, -1, -2, -2, -2, -2, -3, -3, -4, -4, -5, -5, -6, -7, -7, -8, -9, -10, -11, -13, -14, -16, -17,
    -19, -21, -24, -26, -29, -31, -35, -38, -41, -45, -49, -53, -58, -63, -68, -73, -79, -85, -91, -97, -104, -111,
    -117, -125, -132, -139, -147, -154, -161, -169, -176, -183, -190, -196, -202, -208, 213, 218, 222, 225, 227, 228,
    228, 227, 224, 221, 215, 208, 200, 189, 177, 163, 146, 127, 106, 83, 57, 29, -2, -36, -72, -111, -153, -197, -244,
    -294, -347, -401, -459, -519, -581, -645, -711, -779, -848, -919, -991, -1064, -1137, -1210, -1283, -1356, -1428,
    -1498, -1567, -1634, -1698, -1759, -1817, -1870, -1919, -1962, -2001, -2032, -2057, -2075, -2085, -2087, -2080,
    -2063, 2037, 2000, 1952, 1893, 1822, 1739, 1644, 1535, 1414, 1280, 1131, 970, 794, 605, 402, 185, -45, -288, -545,
    -814, -1095, -1388, -1692, -2006, -2330, -2663, -3004, -3351, -3705, -4063, -4425, -4788, -5153, -5517, -5879,
    -6237, -6589, -6935, -7271, -7597, -7910, -8209, -8491, -8755, -8998, -9219, -9416, -9585, -9727, -9838, -9916,
    -9959, -9966, -9935, -9863, -9750, -9592, -9389, -9139, -8840, -8492, -8092, -7640, -7134, 6574, 5959, 5288, 4561,
    3776, 2935, 2037, 1082, 70, -998, -2122, -3300, -4533, -5818, -7154, -8540, -9975, -11455, -12980, -14548, -16155,
    -17799, -19478, -21189, -22929, -24694, -26482, -28289, -30112, -31947, -33791, -35640, -37489, -39336, -41176,
    -43006, -44821, -46617, -48390, -50137, -51853, -53534, -55178, -56778, -58333, -59838, -61289, -62684, -64019,
    -65290, -66494, -67629, -68692, -69679, -70590, -71420, -72169, -72835, -73415, -73908, -74313, -74630, -74856,
    -74992, 75038};

struct Book {
    const uint16_t* code;
    const uint8_t* length;
    uint32_t side;
};
constexpr Book kBooks[] = {{kCode1, kLength1, 2},    {kCode2, kLength2, 3},    {kCode3, kLength3, 3},
                           {kCode5, kLength5, 4},    {kCode6, kLength6, 4},    {kCode7, kLength7, 6},
                           {kCode8, kLength8, 6},    {kCode9, kLength9, 6},    {kCode10, kLength10, 8},
                           {kCode11, kLength11, 8},  {kCode12, kLength12, 8},  {kCode13, kLength13, 16},
                           {kCode15, kLength15, 16}, {kCode16, kLength16, 16}, {kCode24, kLength24, 16},
                           {kCode32, kLength32, 4}};
constexpr uint32_t kQuads = 15;
// By the number in the file: the book above, and the further bits of the largest value.
constexpr int8_t kBookOf[32] = {-1, 0,  1,  2,  -1, 3,  4,  5,  6,  7,  8,  9,  10, 11, -1, 12,
                                13, 13, 13, 13, 13, 13, 13, 13, 14, 14, 14, 14, 14, 14, 14, 14};
constexpr uint8_t kFurtherBits[32] = {0, 0, 0, 0, 0, 0, 0, 0,  0,  0, 0, 0, 0, 0, 0,  0,
                                      1, 2, 3, 4, 6, 8, 10, 13, 4, 5, 6, 7, 8, 9, 11, 13};

// Table 3-B.8 and its like in 13818-3: where the scale factors' bands begin. By rate: 44100, 48000, 32000, the halves
// of these, and their quarters.
constexpr uint16_t kLong[9][23] = {
    {0, 4, 8, 12, 16, 20, 24, 30, 36, 44, 52, 62, 74, 90, 110, 134, 162, 196, 238, 288, 342, 418, 576},
    {0, 4, 8, 12, 16, 20, 24, 30, 36, 42, 50, 60, 72, 88, 106, 128, 156, 190, 230, 276, 330, 384, 576},
    {0, 4, 8, 12, 16, 20, 24, 30, 36, 44, 54, 66, 82, 102, 126, 156, 194, 240, 296, 364, 448, 550, 576},
    {0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576},
    {0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 114, 136, 162, 194, 232, 278, 332, 394, 464, 540, 576},
    {0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576},
    {0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576},
    {0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576},
    {0, 12, 24, 36, 48, 60, 72, 88, 108, 132, 160, 192, 232, 280, 336, 400, 476, 566, 568, 570, 572, 574, 576}};
constexpr uint16_t kShort[9][14] = {{0, 4, 8, 12, 16, 22, 30, 40, 52, 66, 84, 106, 136, 192},
                                    {0, 4, 8, 12, 16, 22, 28, 38, 50, 64, 80, 100, 126, 192},
                                    {0, 4, 8, 12, 16, 22, 30, 42, 58, 78, 104, 138, 180, 192},
                                    {0, 4, 8, 12, 18, 24, 32, 42, 56, 74, 100, 132, 174, 192},
                                    {0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 136, 180, 192},
                                    {0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192},
                                    {0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192},
                                    {0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192},
                                    {0, 8, 16, 24, 36, 52, 72, 96, 124, 160, 162, 164, 166, 192}};
constexpr uint8_t kAlwaysPlaced = 255;
constexpr uint8_t kPretab[22] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 3, 2, 0};

// What takes time to work out, once.
struct Tables {
    // The books as trees: two ways on from each place, below 0 a pair's number (less one).
    std::vector<std::array<int16_t, 2>> tree[16];
    std::array<float, 8207> power;  // n^(4/3)
    float window[512];
    float turn[4][36];       // the four kinds of block
    float long_wave[36][18], short_wave[12][6];
    float cs[8], ca[8];
    float half[31];          // 1 / (2 cos) for the sums over 32, 16, 8, 4 and 2
    Tables() {
        for (uint32_t b = 0; b < 16; ++b) {
            auto& t = tree[b];
            t.push_back({0, 0});
            for (uint32_t v = 0; v < kBooks[b].side * kBooks[b].side; ++v) {
                size_t at = 0;
                for (uint32_t n = kBooks[b].length[v]; n-- > 0;) {
                    const uint32_t way = kBooks[b].code[v] >> n & 1;
                    if (!n) {
                        t[at][way] = int16_t(-int32_t(v) - 1);
                    } else {
                        if (!t[at][way]) t[at][way] = int16_t(t.size()), t.push_back({0, 0});
                        at = size_t(t[at][way]);
                    }
                }
            }
        }
        for (size_t i = 0; i < power.size(); ++i) power[i] = float(std::pow(double(i), 4.0 / 3.0));
        for (int i = 0; i <= 256; ++i) window[i] = float(kWindow[i]) / 65536.0f;
        for (int i = 257; i < 512; ++i) window[i] = i % 64 ? -window[512 - i] : window[512 - i];
        constexpr double pi = std::numbers::pi;
        for (int i = 0; i < 36; ++i) {
            const float sine = float(std::sin(pi / 36 * (i + 0.5)));
            turn[0][i] = sine;
            turn[1][i] = i < 18 ? sine : i < 24 ? 1.0f : i < 30 ? float(std::sin(pi / 12 * (i - 18 + 0.5))) : 0.0f;
            turn[3][i] = i < 6 ? 0.0f : i < 12 ? float(std::sin(pi / 12 * (i - 6 + 0.5))) : i < 18 ? 1.0f : sine;
            turn[2][i] = i < 12 ? float(std::sin(pi / 12 * (i + 0.5))) : 0.0f;
            for (int k = 0; k < 18; ++k) long_wave[i][k] = float(std::cos(pi / 72 * (2 * i + 19) * (2 * k + 1)));
        }
        for (int i = 0; i < 12; ++i)
            for (int k = 0; k < 6; ++k) short_wave[i][k] = float(std::cos(pi / 24 * (2 * i + 7) * (2 * k + 1)));
        constexpr double c[8] = {-0.6, -0.535, -0.33, -0.185, -0.095, -0.041, -0.0142, -0.0037};
        for (int i = 0; i < 8; ++i) {
            const double length = std::sqrt(1 + c[i] * c[i]);
            cs[i] = float(1 / length), ca[i] = float(c[i] / length);
        }
        float* h = half;
        for (int n = 32; n > 1; n /= 2)
            for (int i = 0; i < n / 2; ++i) *h++ = float(0.5 / std::cos(pi * (2 * i + 1) / (2 * n)));
    }
};
const Tables& tables() {
    static const Tables t;
    return t;
}

// ------------------------------------------------------------ a frame's header
struct Header {
    bool low = false;  // 13818-3's lower rates: one granule
    uint32_t rate_index = 0, rate = 0, size = 0, mode = 0, extension = 0, channels = 2;
    bool checked = false;  // two bytes of a checksum follow
    uint32_t side() const { return low ? (channels == 1 ? 9 : 17) : channels == 1 ? 17 : 32; }
    uint32_t samples() const { return low ? 576 : 1152; }
};
bool read_header(const uint8_t* p, Header* h) {
    constexpr uint16_t kHigh[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
                       kLow[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    constexpr uint32_t kRates[] = {44100, 48000, 32000};
    const uint32_t version = p[1] >> 3 & 3, bits = p[2] >> 4, rate = p[2] >> 2 & 3;
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0 || version == 1 || (p[1] >> 1 & 3) != 1) return false;
    if (!bits || bits == 15 || rate == 3) return false;
    const uint32_t quarter = version == 0 ? 2 : version == 2 ? 1 : 0;
    h->low = version != 3;
    h->rate_index = rate + 3 * quarter;
    h->rate = kRates[rate] >> quarter;
    h->checked = !(p[1] & 1);
    h->mode = p[3] >> 6, h->extension = p[3] >> 4 & 3;
    h->channels = h->mode == 3 ? 1 : 2;
    const uint32_t kilobits = h->low ? kLow[bits] : kHigh[bits];
    h->size = (h->low ? 72000u : 144000u) * kilobits / h->rate + (p[2] >> 1 & 1);
    return h->size > 4 + h->side() + (h->checked ? 2 : 0);
}

uint32_t big32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// The side information, read bit by bit.
struct Bits {
    const uint8_t* p;
    uint32_t at = 0;
    uint32_t get(uint32_t n) {
        uint32_t v = 0;
        for (; n; --n, ++at) v = v << 1 | (p[at >> 3] >> (7 - (at & 7)) & 1);
        return v;
    }
};

// Sums of 32 values with cosines, B[j] = sum S[k] cos((2k + 1) j pi / 64), by halves (Lee's way).
template <int N>
void cosines(const float* in, float* out, const float* half) {
    if constexpr (N == 1) {
        out[0] = in[0];
    } else {
        float a[N / 2], b[N / 2], even[N / 2], odd[N / 2];
        for (int i = 0; i < N / 2; ++i) a[i] = in[i] + in[N - 1 - i], b[i] = (in[i] - in[N - 1 - i]) * half[i];
        cosines<N / 2>(a, even, half + N / 2);
        cosines<N / 2>(b, odd, half + N / 2);
        for (int i = 0; i < N / 2 - 1; ++i) out[2 * i] = even[i], out[2 * i + 1] = odd[i] + odd[i + 1];
        out[N - 2] = even[N / 2 - 1], out[N - 1] = odd[N / 2 - 1];
    }
}

}  // namespace

// ------------------------------------------------------------ the file
bool read_mp3(std::span<const uint8_t> file, Mp3File* out, std::string* why) {
    size_t at = 0, end = file.size();
    while (end - at >= 10 && std::memcmp(&file[at], "ID3", 3) == 0) {
        const uint8_t* const p = &file[at];
        const size_t size = size_t(p[6] & 127) << 21 | (p[7] & 127) << 14 | (p[8] & 127) << 7 | (p[9] & 127);
        at = std::min(end, at + 10 + size + (p[5] & 0x10 ? 10 : 0));
    }
    *out = {};
    Header first;
    uint32_t delay = 0, padding = 0;
    bool told = false, tagged = false;
    while (end - at >= 4) {
        Header h;
        const bool good = read_header(&file[at], &h) && h.size <= end - at;
        // The first is one only if another like it follows; later, what isn't a frame is passed over.
        if (good && out->frames.empty() && !told) {
            Header next;
            const size_t then = at + h.size;
            if (end - then >= 4 && !(read_header(&file[then], &next) && next.rate == h.rate)) {
                ++at;
                continue;
            }
            first = h;
            // An encoder's own frame, with what it added at both ends.
            const size_t tag = 4 + h.side();
            if (h.size >= tag + 8 &&
                (!std::memcmp(&file[at + tag], "Xing", 4) || !std::memcmp(&file[at + tag], "Info", 4))) {
                told = true;
                const uint32_t flags = big32(&file[at + tag + 4]);
                const size_t own = tag + 8 + (flags & 1 ? 4 : 0) + (flags & 2 ? 4 : 0) + (flags & 4 ? 100 : 0) +
                                   (flags & 8 ? 4 : 0);
                if (h.size >= own + 24 && file[at + own]) {
                    const uint8_t* const d = &file[at + own + 21];
                    tagged = true;
                    delay = uint32_t(d[0] << 4 | d[1] >> 4), padding = uint32_t((d[1] & 15) << 8 | d[2]);
                }
                at += h.size;
                continue;
            }
        }
        if (!good || h.rate != first.rate) {
            ++at;
            continue;
        }
        out->frames.push_back(uint32_t(at));
        at += h.size;
    }
    if (out->frames.empty()) return *why = "no MPEG layer III sound in it", false;
    out->rate = first.rate, out->channels = first.channels, out->frame_samples = first.samples();
    const uint64_t all = uint64_t(out->frames.size()) * out->frame_samples;
    // A decoder is 529 samples behind; the padding at the end is after the delay as the encoder counts it.
    if (tagged && delay + 529ull < all) out->skip = delay + 529;
    const uint64_t cut = out->skip + (out->skip && padding > 529 ? padding - 529 : 0);
    if (all - out->skip > 0xFFFFFFF0u) return *why = "an MP3 file that is too long", false;
    out->samples = uint32_t(all - (cut < all ? cut : out->skip));
    return true;
}

uint32_t Mp3File::preroll(std::span<const uint8_t> file, uint32_t n) const {
    // The frame before it for the overlapping halves, and one more for the filter's memory; then those whose bytes
    // the earliest of these may still need: 511 at the most.
    uint32_t at = n > 2 ? n - 2 : 0, bytes = 0;
    while (at && bytes < 511) {
        Header h;
        if (read_header(&file[frames[--at]], &h)) bytes += h.size - 4 - h.side() - (h.checked ? 2 : 0);
    }
    return at;
}

// ------------------------------------------------------------ the decoder
struct Mp3Decoder::Granule {
    uint32_t part = 0, big = 0, gain = 0, scale_bits = 0;
    uint32_t kind = 0;  // of block: 0 plain, 1 before and 3 after short ones, 2 short
    bool mixed = false, preflag = false, coarse = false, second_quads = false;
    uint32_t book[3] = {}, block_gain[3] = {}, region[2] = {};
    uint32_t top = 0;  // the lines from here on are 0
    uint8_t factor[39] = {}, no_place[39] = {};  // by band, a short one's three windows in turn; intensity's "nowhere"
    float line[576] = {};
};

void Mp3Decoder::reset() {
    main_.clear();
    factors_ = {};
    overlap_ = {};
    wave_ = {};
    wave_at_ = {};
}

uint32_t Mp3Decoder::bits(uint32_t n) {
    uint32_t v = 0;
    for (; n; --n, ++bit_) v = v << 1 | (bit_ >> 3 < main_.size() ? main_[bit_ >> 3] >> (7 - (bit_ & 7)) & 1u : 0u);
    return v;
}

void Mp3Decoder::decode(std::span<const uint8_t> frame, int16_t* out) {
    const Tables& t = tables();
    Header h;
    if (frame.size() < 4 || !read_header(frame.data(), &h) || h.size > frame.size()) return;
    const uint32_t granules = h.low ? 1 : 2;
    std::fill_n(out, size_t(h.samples()) * 2, int16_t(0));
    Bits side{frame.data() + 4 + (h.checked ? 2 : 0)};
    const uint32_t body = 4 + (h.checked ? 2 : 0) + h.side();

    Granule g[2][2];
    const uint32_t back = side.get(h.low ? 8 : 9);
    side.get(h.low ? (h.channels == 1 ? 1 : 2) : h.channels == 1 ? 5 : 3);
    uint32_t shared[2] = {};
    if (!h.low)
        for (uint32_t ch = 0; ch < h.channels; ++ch) shared[ch] = side.get(4);
    const uint16_t* const longs = kLong[h.rate_index];
    const uint16_t* const shorts = kShort[h.rate_index];
    for (uint32_t gr = 0; gr < granules; ++gr)
        for (uint32_t ch = 0; ch < h.channels; ++ch) {
            Granule& x = g[gr][ch];
            x.part = side.get(12), x.big = std::min(side.get(9), 288u), x.gain = side.get(8);
            x.scale_bits = side.get(h.low ? 9 : 4);
            if (side.get(1)) {
                x.kind = side.get(2), x.mixed = side.get(1) != 0;
                x.book[0] = side.get(5), x.book[1] = side.get(5);
                for (uint32_t& w : x.block_gain) w = side.get(3);
                // The first region's end isn't in the file.
                x.region[0] = x.kind == 2 ? 3u * shorts[3] : longs[8];
                x.region[1] = 576;
            } else {
                for (uint32_t& b : x.book) b = side.get(5);
                const uint32_t a = side.get(4), b = side.get(3);
                x.region[0] = longs[a + 1], x.region[1] = longs[std::min(a + b + 2, 22u)];
            }
            if (!h.low) x.preflag = side.get(1) != 0;
            x.coarse = side.get(1) != 0, x.second_quads = side.get(1) != 0;
        }

    // The frame's own bytes after what it uses of those before.
    const bool whole = back <= main_.size();
    if (whole) main_.erase(main_.begin(), main_.end() - back);
    main_.insert(main_.end(), frame.begin() + body, frame.begin() + h.size);
    bit_ = 0;
    if (!whole) {  // (a start in the middle: nothing to hear yet)
        if (main_.size() > 2048) main_.erase(main_.begin(), main_.end() - 2048);
        return;
    }

    for (uint32_t gr = 0; gr < granules; ++gr) {
        for (uint32_t ch = 0; ch < h.channels; ++ch) {
            Granule& x = g[gr][ch];
            const uint32_t end = bit_ + x.part;
            // ---- Scale factors: 21 bands, or 12 of three windows, or 8 and 9 (mixed; 6 at the lower rates).
            auto& kept = factors_[ch];
            const bool is_short = x.kind == 2;
            const uint32_t plain = is_short ? (x.mixed ? (h.low ? 6u : 8u) : 0u) : 21u, first_short = x.mixed ? 3u : 0u;
            const uint32_t count = is_short ? plain + 3 * (12 - first_short) : 21;
            if (!h.low) {
                constexpr uint8_t kFirst[16] = {0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4},
                                  kSecond[16] = {0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3};
                const uint32_t one = kFirst[x.scale_bits], two = kSecond[x.scale_bits];
                if (is_short) {
                    const uint32_t middle = plain + 3 * (6 - first_short);
                    for (uint32_t i = 0; i < count; ++i) kept[i] = uint8_t(bits(i < middle ? one : two));
                } else {
                    constexpr uint8_t kGroup[5] = {0, 6, 11, 16, 21};
                    for (uint32_t k = 0; k < 4; ++k) {
                        if (gr && shared[ch] >> (3 - k) & 1) continue;  // the first granule's
                        for (uint32_t i = kGroup[k]; i < kGroup[k + 1]; ++i) kept[i] = uint8_t(bits(k < 2 ? one : two));
                    }
                }
                for (uint32_t i = count; i < 39; ++i) kept[i] = 0;
                std::fill_n(x.no_place, 39, uint8_t(7));
            } else {
                uint32_t n = x.scale_bits, size[4] = {};
                const bool place = h.mode == 1 && h.extension & 1 && ch == 1;
                static constexpr uint8_t kCounts[6][3][4] = {
                    {{6, 5, 5, 5}, {9, 9, 9, 9}, {6, 9, 9, 9}},        {{6, 5, 7, 3}, {9, 9, 12, 6}, {6, 9, 12, 6}},
                    {{11, 10, 0, 0}, {18, 18, 0, 0}, {15, 18, 0, 0}},  {{7, 7, 7, 0}, {12, 12, 12, 0}, {6, 15, 12, 0}},
                    {{6, 6, 6, 3}, {12, 9, 9, 6}, {6, 12, 9, 6}},      {{8, 8, 5, 0}, {15, 12, 9, 0}, {6, 18, 9, 0}}};
                uint32_t row = 0;
                if (!place) {
                    if (n < 400)
                        size[0] = (n >> 4) / 5, size[1] = (n >> 4) % 5, size[2] = (n & 15) >> 2, size[3] = n & 3;
                    else if (n < 500)
                        n -= 400, row = 1, size[0] = (n >> 2) / 5, size[1] = (n >> 2) % 5, size[2] = n & 3;
                    else n -= 500, row = 2, size[0] = n / 3, size[1] = n % 3, x.preflag = true;
                } else {
                    n >>= 1;
                    if (n < 180) row = 3, size[0] = n / 36, size[1] = n % 36 / 6, size[2] = n % 36 % 6;
                    else if (n < 244)
                        n -= 180, row = 4, size[0] = (n & 63) >> 4, size[1] = (n & 15) >> 2, size[2] = n & 3;
                    else n -= 244, row = 5, size[0] = n / 3, size[1] = n % 3;
                }
                const uint8_t* const counts = kCounts[row][is_short ? (x.mixed ? 2 : 1) : 0];
                uint32_t i = 0;
                for (uint32_t k = 0; k < 4; ++k)
                    for (uint32_t j = 0; j < counts[k] && i < 39; ++j, ++i) {
                        kept[i] = uint8_t(bits(size[k]));
                        x.no_place[i] = uint8_t(size[k] ? (1u << size[k]) - 1 : kAlwaysPlaced);
                    }
                for (; i < 39; ++i) kept[i] = 0, x.no_place[i] = kAlwaysPlaced;
            }
            std::copy(kept.begin(), kept.end(), x.factor);
            read_granule(x, ch, gr, end);

            // ---- From whole numbers to the lines' sizes, band by band.
            const int gain = int(x.gain) - 210;
            const float step = x.coarse ? 1.0f : 0.5f;
            const auto size_of = [](float quarters) { return std::exp2(quarters * 0.25f); };
            uint32_t at = 0;
            for (uint32_t b = 0; b < (is_short ? plain : 22u) && at < x.top; ++b) {
                const uint32_t to = std::min<uint32_t>(longs[b + 1], x.top);
                const uint32_t f = (b < 21 ? x.factor[b] : 0u) + (x.preflag ? kPretab[b] : 0u);
                const float by = size_of(float(gain) - 4 * step * float(f));
                for (; at < to; ++at) x.line[at] *= by;
            }
            if (is_short)
                for (uint32_t b = first_short, i = plain; b < 13 && at < x.top; ++b)
                    for (uint32_t w = 0; w < 3; ++w, ++i) {
                        const uint32_t f = b < 12 ? x.factor[i] : 0u;
                        const float by = size_of(float(gain - 8 * int(x.block_gain[w])) - 4 * step * float(f));
                        for (uint32_t n = shorts[b + 1] - shorts[b]; n; --n, ++at) x.line[at] *= by;
                    }
        }

        // ---- The two channels from what they share.
        if (h.channels == 2 && h.mode == 1 && h.extension) {
            Granule &l = g[gr][0], &r = g[gr][1];
            const bool sum = (h.extension & 2) != 0;
            const auto both = [&](uint32_t from, uint32_t to) {
                if (!sum) return;
                constexpr float k = float(std::numbers::sqrt2 / 2);
                for (uint32_t i = from; i < to; ++i) {
                    const float m = l.line[i], s = r.line[i];
                    l.line[i] = (m + s) * k, r.line[i] = (m - s) * k;
                }
            };
            // One channel's sound, and where between the two it is.
            const auto placed = [&](uint32_t from, uint32_t to, uint32_t place, uint32_t nowhere) {
                if (place == nowhere) return both(from, to);
                float a = 1, b = 1;
                if (!h.low) {
                    const double tangent = std::tan(double(place) * std::numbers::pi / 12);
                    a = place == 6 ? 1.0f : float(tangent / (1 + tangent));
                    b = place == 6 ? 0.0f : float(1 / (1 + tangent));
                } else if (place) {
                    const float by = std::exp2(-float((place + 1) / 2) * (r.scale_bits & 1 ? 0.5f : 0.25f));
                    (place & 1 ? a : b) = by;
                }
                for (uint32_t i = from; i < to; ++i) {
                    const float v = l.line[i];
                    l.line[i] = v * a, r.line[i] = v * b;
                }
            };
            if (!(h.extension & 1)) {
                both(0, std::max(l.top, r.top));
            } else {
                // From the top down, as far as the right channel has nothing of its own.
                const auto empty = [&](uint32_t from, uint32_t to) {
                    return std::all_of(r.line + from, r.line + to, [](float v) { return v == 0; });
                };
                uint32_t plain = 22;
                bool none = true;
                if (r.kind == 2) {
                    plain = r.mixed ? (h.low ? 6u : 8u) : 0u;
                    const uint32_t first_short = r.mixed ? 3u : 0u;
                    for (uint32_t w = 0; w < 3; ++w) {
                        bool above = true;
                        for (uint32_t b = 13; b-- > first_short;) {
                            const uint32_t width = shorts[b + 1] - shorts[b], from = 3u * shorts[b] + w * width;
                            above = above && empty(from, from + width);
                            const uint32_t i = plain + 3 * (std::min(b, 11u) - first_short) + w;
                            if (above) placed(from, from + width, r.factor[i], r.no_place[i]);
                            else both(from, from + width);
                        }
                        none = none && above;
                    }
                }
                for (uint32_t b = plain; b-- > 0;) {
                    none = none && empty(longs[b], longs[b + 1]);
                    const uint32_t i = std::min(b, 20u);
                    if (none) placed(longs[b], longs[b + 1], r.factor[i], r.no_place[i]);
                    else both(longs[b], longs[b + 1]);
                }
            }
            l.top = r.top = h.extension & 1 ? 576 : std::max(l.top, r.top);
        }

        for (uint32_t ch = 0; ch < h.channels; ++ch) {
            Granule& x = g[gr][ch];
            const bool is_short = x.kind == 2;
            // ---- Short blocks: each window's lines by turns.
            if (is_short) {
                float sorted[576];
                const uint32_t first = x.mixed ? 3u : 0u;
                for (uint32_t b = first; b < 13; ++b) {
                    const uint32_t from = 3u * shorts[b], width = shorts[b + 1] - shorts[b];
                    for (uint32_t i = 0; i < width; ++i)
                        for (uint32_t w = 0; w < 3; ++w) sorted[from + 3 * i + w] = x.line[from + w * width + i];
                }
                std::copy(sorted + 3 * shorts[first], sorted + 576, x.line + 3 * shorts[first]);
            }
            // ---- The bands' overlap taken back.
            const uint32_t joins = !is_short ? 31 : x.mixed ? 1 : 0;
            for (uint32_t b = 1; b <= joins; ++b)
                for (uint32_t i = 0; i < 8; ++i) {
                    float &a = x.line[18 * b - 1 - i], &c = x.line[18 * b + i];
                    const float u = a, d = c;
                    a = u * t.cs[i] - d * t.ca[i], c = d * t.cs[i] + u * t.ca[i];
                }
            // ---- To 18 moments of each of the 32 bands.
            float moments[18][32];
            for (uint32_t b = 0; b < 32; ++b) {
                const float* const in = &x.line[18 * b];
                float wave[36] = {};
                const bool long_here = !is_short || (x.mixed && b < 2);
                const bool nothing = std::all_of(in, in + 18, [](float v) { return v == 0; });
                if (nothing) {
                } else if (long_here) {
                    // (Each half is its own mirror, the first with its sign turned: only 18 are worked out.)
                    const float* const shape = t.turn[is_short ? 0 : x.kind];
                    for (uint32_t i = 0; i < 9; ++i) {
                        float a = 0, c = 0;
                        for (uint32_t k = 0; k < 18; ++k)
                                a += in[k] * t.long_wave[i][k], c += in[k] * t.long_wave[18 + i][k];
                        wave[i] = a * shape[i], wave[17 - i] = -a * shape[17 - i];
                        wave[18 + i] = c * shape[18 + i], wave[35 - i] = c * shape[35 - i];
                    }
                } else {
                    for (uint32_t w = 0; w < 3; ++w)
                        for (uint32_t i = 0; i < 12; ++i) {
                            float a = 0;
                            for (uint32_t k = 0; k < 6; ++k) a += in[3 * k + w] * t.short_wave[i][k];
                            wave[6 + 6 * w + i] += a * t.turn[2][i];
                        }
                }
                float* const over = &overlap_[ch][18 * b];
                for (uint32_t i = 0; i < 18; ++i) {
                    const float v = wave[i] + over[i];
                    over[i] = wave[18 + i];
                    moments[i][b] = b & i & 1 ? -v : v;
                }
            }
            for (uint32_t i = 0; i < 18; ++i) synthesise(ch, moments[i], out + 2 * (size_t(gr) * 576 + 32 * i) + ch);
        }
    }
    if (h.channels == 1)
        for (uint32_t i = 0; i < h.samples(); ++i) out[2 * i + 1] = out[2 * i];
    if (main_.size() > 511) main_.erase(main_.begin(), main_.end() - 511);
}

// The lines as whole numbers' 4/3 powers, with their signs.
void Mp3Decoder::read_granule(Granule& g, uint32_t, uint32_t, uint32_t end) {
    const Tables& t = tables();
    const auto next = [&](uint32_t book) {
        const auto& tree = t.tree[book];
        int32_t at = 0;
        do at = tree[size_t(at)][bits(1)];
        while (at > 0);
        return uint32_t(-at - 1);
    };
    uint32_t i = 0;
    for (uint32_t r = 0; r < 3; ++r) {
        const uint32_t to = std::min(2 * g.big, r < 2 ? g.region[r] : 576u);
        const int book = kBookOf[g.book[r]];
        const uint32_t further = kFurtherBits[g.book[r]];
        if (book < 0) {
            i = std::max(i, to);
            continue;
        }
        const uint32_t side = kBooks[book].side;
        while (i < to && bit_ < end) {
            const uint32_t pair = next(uint32_t(book));
            uint32_t value[2] = {pair / side, pair % side};
            for (uint32_t& v : value) {
                if (v == 15 && further) v += bits(further);
                const float size = t.power[v];
                g.line[i++] = v && bits(1) ? -size : size;
            }
        }
    }
    while (i + 4 <= 576 && bit_ < end) {
        const uint32_t v = g.second_quads ? 15 - bits(4) : next(kQuads);
        float four[4];
        for (uint32_t k = 0; k < 4; ++k) four[k] = v >> (3 - k) & 1 ? (bits(1) ? -1.0f : 1.0f) : 0.0f;
        if (bit_ > end) break;  // (the last code wasn't one: what was left over)
        std::copy_n(four, 4, &g.line[i]);
        i += 4;
    }
    g.top = i;
    bit_ = end;
}

// 32 samples from one moment of the 32 bands: every other of `out`.
void Mp3Decoder::synthesise(uint32_t ch, const float* bands, int16_t* out) {
    const Tables& t = tables();
    float b[32];
    cosines<32>(bands, b, t.half);
    auto& wave = wave_[ch];
    uint32_t& at = wave_at_[ch];
    at = (at - 64) & 1023;
    float* const v = &wave[at];
    for (uint32_t i = 0; i < 16; ++i) v[i] = b[16 + i];
    v[16] = 0;
    for (uint32_t i = 17; i < 48; ++i) v[i] = -b[48 - i];
    v[48] = -b[0];
    for (uint32_t i = 49; i < 64; ++i) v[i] = -b[i - 48];
    float sum[32] = {};
    for (uint32_t k = 0; k < 8; ++k) {
        const float *const one = &wave[(at + 128 * k) & 1023], *const two = &wave[(at + 128 * k + 64) & 1023];
        const float* const d = &t.window[64 * k];
        for (uint32_t j = 0; j < 32; ++j) sum[j] += one[j] * d[j] + two[32 + j] * d[32 + j];
    }
    for (uint32_t j = 0; j < 32; ++j)
        out[2 * j] = int16_t(std::clamp(std::lrintf(sum[j] * 32768.0f), -32768L, 32767L));
}

}  // namespace qilin::audio
