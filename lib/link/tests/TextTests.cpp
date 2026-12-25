// SPDX-License-Identifier: MIT
// The case of the names both sides compare (Text.h: lower_letter, upper_letter, fold_case): ASCII, Latin-1, the pairs
// U+0100-U+012F, the capital sharp s, Cyrillic; what it leaves as it is; text that is no UTF-8 kept as its bytes. And
// the code points both ways.
#include <cm/link/Text.h>

#include <boost/test/unit_test.hpp>

using namespace cm::link;
using namespace std::string_literals;

BOOST_AUTO_TEST_SUITE(text_case)

BOOST_AUTO_TEST_CASE(the_letters_of_the_names_fold_both_ways)
{
    // ASCII.
    BOOST_TEST((lower_letter(U'A') == U'a'));
    BOOST_TEST((lower_letter(U'Z') == U'z'));
    BOOST_TEST((upper_letter(U'q') == U'Q'));
    BOOST_TEST((lower_letter(U'@') == U'@'));
    BOOST_TEST((lower_letter(U'[') == U'['));
    // Latin-1: À-Ö, Ø-Þ; × and ÷ are no letters.
    BOOST_TEST((lower_letter(U'À') == U'à'));
    BOOST_TEST((lower_letter(U'Ö') == U'ö'));
    BOOST_TEST((lower_letter(U'Þ') == U'þ'));
    BOOST_TEST((upper_letter(U'é') == U'É'));
    BOOST_TEST((lower_letter(U'×') == U'×'));
    BOOST_TEST((upper_letter(U'÷') == U'÷'));
    // Latin Extended-A, the pairs up to U+012F; past them, as they are.
    BOOST_TEST((lower_letter(U'Ā') == U'ā'));
    BOOST_TEST((upper_letter(U'į') == U'Į'));
    BOOST_TEST((lower_letter(U'Ł') == U'Ł'));
    BOOST_TEST((upper_letter(U'ł') == U'ł'));
    // The sharp s, both ways.
    BOOST_TEST((lower_letter(U'ẞ') == U'ß'));
    BOOST_TEST((upper_letter(U'ß') == U'ẞ'));
    // Cyrillic А-Я and Ё.
    BOOST_TEST((lower_letter(U'А') == U'а'));
    BOOST_TEST((lower_letter(U'Я') == U'я'));
    BOOST_TEST((lower_letter(U'Ё') == U'ё'));
    BOOST_TEST((upper_letter(U'ж') == U'Ж'));
    BOOST_TEST((upper_letter(U'ё') == U'Ё'));
    // Others as they are: Greek, digits, CJK, the other Cyrillic letters.
    BOOST_TEST((lower_letter(U'Ω') == U'Ω'));
    BOOST_TEST((upper_letter(U'ω') == U'ω'));
    BOOST_TEST((lower_letter(U'7') == U'7'));
    BOOST_TEST((lower_letter(U'語') == U'語'));
    BOOST_TEST((lower_letter(U'Ѐ') == U'Ѐ'));
}

BOOST_AUTO_TEST_CASE(a_name_folds_to_its_key)
{
    BOOST_TEST(fold_case("Maria") == "maria");
    BOOST_TEST(fold_case("CAFÉ") == "café");
    BOOST_TEST(fold_case("МИР Ёлка") == "мир ёлка");
    BOOST_TEST(fold_case("ĀĒĪ") == "āēī");
    BOOST_TEST(fold_case("ẞtraße") == "ßtraße");
    BOOST_TEST(fold_case("Łódź") == "Łódź"); // Ł kept, ó already small
    BOOST_TEST(fold_case("Ωmega") == "Ωmega");
    BOOST_TEST(fold_case("") == "");
    // No UTF-8 (or a NUL): its bytes as they are, the ASCII letters too.
    BOOST_TEST(fold_case("A\xFF"s) == "A\xFF"s);
    BOOST_TEST(fold_case("AB\0C"s) == "AB\0C"s);
}

BOOST_AUTO_TEST_CASE(code_points_both_ways)
{
    auto const points = code_points("aé語😀");
    BOOST_TEST_REQUIRE(points.has_value());
    BOOST_TEST((*points == U"aé語😀"));
    BOOST_TEST(from_code_points(*points) == "aé語😀");
    BOOST_TEST(!code_points("\xC3").has_value());
    BOOST_TEST(!code_points("\xED\xA0\x80").has_value()); // a surrogate
}

BOOST_AUTO_TEST_SUITE_END()
