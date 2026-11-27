/* Copyright (C) Event Registry d.o.o. - All Rights Reserved
 * Unauthorized copying of this file, via any medium is strictly prohibited
 * Proprietary and confidential
 */

#include <qminer.h>
#include <qminer_storage.h>

#include "gtest/gtest.h"

using namespace TQm;
using namespace TQm::TStorage;

// Tests for the two layouts of the text positions (TIndex::TQmGixItemPos):
//  - narrow: 3 positions of 10 bits per item, the positions wrap after 1023 tokens
//  - wide: 2 positions of 15 bits per item, the positions wrap after 32767 tokens
// With the narrow layout two words that are 1023 tokens apart look adjacent, so a
// phrase matches a long text that does not contain it. The wide layout is chosen per
// index (TIndex::SetPosWide) and an index with positions keeps the one it has.

namespace {

static const uint64 PwStoreCacheSize = 100 * TInt::Mega;
static const uint64 PwIndexCacheSize = 100 * TInt::Mega;

static const char* PosWideSchemaStr =
    "[{ \"name\": \"Article\","
    "   \"fields\": [ { \"name\": \"URI\", \"type\": \"string\", \"primary\": true },"
    "                 { \"name\": \"Body\", \"type\": \"string\", \"store\": \"cache\" } ],"
    "   \"keys\": [ { \"field\": \"Body\", \"type\": \"text_position\" } ],"
    "   \"options\": { \"type\": \"paged\" }"
    "}]";

// splits on spaces and lowercases
class TWideTestTokenizer : public TTokenizer {
public:
    static PTokenizer New() { return new TWideTestTokenizer; }
    // only used by the tests that never load the base, so it needs no serialized form
    void Save(TSOut& SOut) const { }
    void GetTokens(const PSIn& SIn, TStrV& TokenV) const {
        TChA ChA; TChA LnChA;
        while (SIn->GetNextLn(LnChA)) { ChA += LnChA; ChA += ' '; }
        GetTokens(TStr(ChA), TokenV);
    }
    void GetTokens(const TStr& Text, TStrV& TokenV) const {
        TStrV PartV; Text.SplitOnAllCh(' ', PartV);
        TokenV.Clr();
        for (int PartN = 0; PartN < PartV.Len(); PartN++) { TokenV.Add(PartV[PartN].GetLc()); }
    }
};

static void PwInitEnv() {
    if (!TUnicodeDef::IsDef()) { TUnicodeDef::Load("./src/glib/bin/UnicodeDef.Bin"); }
    if (!TQm::TEnv::IsInit()) { TQm::TEnv::Init(); }
}

static void PwClearDir(const TStr& FPath) {
    if (TDir::Exists(FPath)) { TDir::DelNonEmptyDir(FPath); }
    TDir::GenDir(FPath);
}

// a new base in the given position layout. TestTokenizerP: the Body key splits on spaces
// (otherwise it keeps the default tokenizer, which can be saved and loaded)
static PBase PwNewBase(const TStr& FPath, const bool& WideP, const bool& TestTokenizerP = true) {
    PwClearDir(FPath);
    PwInitEnv();
    PBase Base = NewBase(FPath, TJsonVal::GetValFromStr(PosWideSchemaStr), PwIndexCacheSize, PwStoreCacheSize, true);
    if (TestTokenizerP) {
        const PIndexVoc IndexVoc = Base->GetIndexVoc();
        IndexVoc->PutTokenizer(IndexVoc->GetKeyId(Base->GetStoreByStoreNm("Article")->GetStoreId(), "Body"), TWideTestTokenizer::New());
    }
    Base->GetIndex()->SetPosWide(WideP);
    return Base;
}

class TPwWords {
public:
    THash<TInt, TStr> PosWordH;
    TPwWords& Add(const int& Pos, const TStr& Word) { PosWordH.AddDat(Pos, Word); return *this; }
};

// a text of Len words: every word is a filler word of its own (letters only), except
// for the given words at the given 0-based positions
static TStr PwText(const int& Len, const TPwWords& Words) {
    TChA ChA;
    for (int WordN = 0; WordN < Len; WordN++) {
        if (WordN > 0) { ChA += ' '; }
        if (Words.PosWordH.IsKey(WordN)) { ChA += Words.PosWordH.GetDat(WordN); continue; }
        ChA += "filler";
        int Val = WordN;
        for (int ChN = 0; ChN < 4; ChN++) { ChA += char('a' + Val % 26); Val /= 26; }
    }
    return TStr(ChA);
}

static uint64 PwAddArticle(const PBase& Base, const TStr& Uri, const TStr& Text) {
    PJsonVal ArtVal = TJsonVal::NewObj();
    ArtVal->AddToObj("URI", Uri);
    ArtVal->AddToObj("Body", Text);
    return Base->GetStoreByStoreNm("Article")->AddRec(ArtVal);
}

// number of records whose Body has the words of the phrase at most MaxDiff apart, in this order
static int PwPhrase(const PBase& Base, const TStr& PhraseStr, const int& MaxDiff = 1) {
    return (int) Base->Search(TQueryItem(Base, "Article", "Body", PhraseStr, MaxDiff))->GetRecs();
}

// the items of a word, as the tokenizer of the Body key writes it
static void PwGetItemV(const PBase& Base, const TStr& WordStr, TVec<TIndex::TQmGixItemPos>& ItemV) {
    const PIndexVoc IndexVoc = Base->GetIndexVoc();
    const int KeyId = IndexVoc->GetKeyId(Base->GetStoreByStoreNm("Article")->GetStoreId(), "Body");
    TStrV TokV; IndexVoc->GetTokenizer(KeyId)->GetTokens(WordStr, TokV);
    ItemV.Clr();
    if (TokV.Len() != 1 || !IndexVoc->IsWordStr(KeyId, TokV[0])) { return; }
    Base->GetIndex()->GetPosItemV(KeyId, IndexVoc->GetWordId(KeyId, TokV[0]), ItemV);
}

static bool PwSetPosWideThrows(const PBase& Base, const bool& WideP) {
    try { Base->GetIndex()->SetPosWide(WideP); }
    catch (PExcept&) { return true; }
    return false;
}

} // namespace

// the bits of the two layouts. The narrow ones are the on-disk format of every existing index
TEST(PosWide, ItemLayouts)
{
    typedef TIndex::TQmGixItemPos TItem;
    EXPECT_EQ(1023, TItem::Modulo);
    EXPECT_EQ(32767, TItem::ModuloWide);
    EXPECT_EQ(8u, sizeof(TItem));

    // an item without positions has no layout
    TItem Empty((uint64) 7);
    EXPECT_TRUE(Empty.Empty());
    EXPECT_FALSE(Empty.IsWide());
    EXPECT_FALSE(Empty.IsNarrow());
    EXPECT_TRUE(Empty.IsSpace());
    EXPECT_EQ(0, Empty.GetPosLen());
    EXPECT_EQ(0u, Empty.GetPosBits());
    EXPECT_EQ(0u, Empty.GetFirstPos());

    // narrow: three positions of 10 bits and the count in the top two bits
    TItem Narrow((uint64) 7);
    EXPECT_FALSE(Narrow.Add(5));
    EXPECT_EQ(5u | (1u << 30), Narrow.GetPosBits());
    EXPECT_TRUE(Narrow.IsNarrow());
    EXPECT_FALSE(Narrow.IsWide());
    EXPECT_TRUE(Narrow.IsSpace());
    EXPECT_FALSE(Narrow.Add(9));
    EXPECT_EQ(5u | (9u << 10) | (2u << 30), Narrow.GetPosBits());
    EXPECT_TRUE(Narrow.IsSpace());
    EXPECT_TRUE(Narrow.Add(1023));
    EXPECT_EQ(5u | (9u << 10) | (1023u << 20) | (3u << 30), Narrow.GetPosBits());
    EXPECT_FALSE(Narrow.IsSpace());
    ASSERT_EQ(3, Narrow.GetPosLen());
    EXPECT_EQ(5, Narrow.GetPos(0));
    EXPECT_EQ(9, Narrow.GetPos(1));
    EXPECT_EQ(1023, Narrow.GetPos(2));
    EXPECT_EQ(5u, Narrow.GetFirstPos());
    EXPECT_EQ(1023, Narrow.GetModulo());
    EXPECT_TRUE(Narrow.IsIn(9));
    EXPECT_FALSE(Narrow.IsIn(10));

    // wide: two positions of 15 bits, the top two bits stay 0
    TItem Wide((uint64) 7);
    EXPECT_FALSE(Wide.Add(5, true));
    EXPECT_EQ(5u, Wide.GetPosBits());
    EXPECT_TRUE(Wide.IsWide());
    EXPECT_FALSE(Wide.IsNarrow());
    EXPECT_TRUE(Wide.IsSpace());
    EXPECT_EQ(1, Wide.GetPosLen());
    EXPECT_TRUE(Wide.Add(32767, true));
    EXPECT_EQ(5u | (32767u << 15), Wide.GetPosBits());
    EXPECT_FALSE(Wide.IsSpace());
    ASSERT_EQ(2, Wide.GetPosLen());
    EXPECT_EQ(5, Wide.GetPos(0));
    EXPECT_EQ(32767, Wide.GetPos(1));
    EXPECT_EQ(5u, Wide.GetFirstPos());
    EXPECT_EQ(32767, Wide.GetModulo());
    EXPECT_TRUE(Wide.IsIn(32767));
    EXPECT_FALSE(Wide.IsIn(9));

    // the stored value of a token position
    EXPECT_EQ(1, TItem::GetPosByModulo(0));
    EXPECT_EQ(1023, TItem::GetPosByModulo(1022));
    EXPECT_EQ(1, TItem::GetPosByModulo(1023));
    EXPECT_EQ(2, TItem::GetPosByModulo(1024, false));
    EXPECT_EQ(1025, TItem::GetPosByModulo(1024, true));
    EXPECT_EQ(32767, TItem::GetPosByModulo(32766, true));
    EXPECT_EQ(1, TItem::GetPosByModulo(32767, true));
}

// the items of a record are ordered by their first position, also above 1023
TEST(PosWide, ItemOrder)
{
    typedef TIndex::TQmGixItemPos TItem;
    // 2000 and 30000 have their low 10 bits the other way around (976 and 304)
    TItem A((uint64) 3); A.Add(2000, true); A.Add(2500, true);
    TItem B((uint64) 3); B.Add(30000, true);
    TItem C((uint64) 4); C.Add(1, true);
    TItem Lo((uint64) 3);
    EXPECT_TRUE(A < B);
    EXPECT_FALSE(B < A);
    EXPECT_TRUE(B < C);
    EXPECT_TRUE(Lo < A);
    EXPECT_FALSE(A == B);
    // equal means the same record and first position
    TItem A2((uint64) 3); A2.Add(2000, true);
    EXPECT_TRUE(A == A2);
    EXPECT_FALSE(A < A2);
    EXPECT_FALSE(A2 < A);

    TVec<TItem> ItemV; ItemV.Add(C); ItemV.Add(B); ItemV.Add(A);
    ItemV.Sort();
    EXPECT_EQ(2000, ItemV[0].GetPos(0));
    EXPECT_EQ(30000, ItemV[1].GetPos(0));
    EXPECT_EQ((uint64) 4, ItemV[2].GetRecId());
    EXPECT_TRUE(ItemV.IsSorted());

    // narrow items keep their order
    TItem N1((uint64) 3); N1.Add(10); N1.Add(900);
    TItem N2((uint64) 3); N2.Add(901);
    EXPECT_TRUE(N1 < N2);
    EXPECT_FALSE(N2 < N1);
}

// both layouts go through the item and the vector serialization unchanged
TEST(PosWide, ItemSaveLoad)
{
    typedef TIndex::TQmGixItemPos TItem;
    TVec<TItem> ItemV;
    { TItem Item((uint64) 1); Item.Add(1); ItemV.Add(Item); }
    { TItem Item((uint64) 1); Item.Add(7); Item.Add(8); Item.Add(1023); ItemV.Add(Item); }
    { TItem Item((uint64) 2); Item.Add(1, true); ItemV.Add(Item); }
    { TItem Item((uint64) 2); Item.Add(1024, true); Item.Add(32767, true); ItemV.Add(Item); }
    ItemV.Add(TItem((uint64) 9));

    // one by one
    for (int ItemN = 0; ItemN < ItemV.Len(); ItemN++) {
        TMOut MOut; ItemV[ItemN].Save(MOut);
        EXPECT_EQ(8, MOut.Len());
        TMIn MIn(MOut.GetBfAddr(), MOut.Len(), false);
        const TItem Loaded(MIn);
        EXPECT_EQ(ItemV[ItemN].GetRecId(), Loaded.GetRecId());
        EXPECT_EQ(ItemV[ItemN].GetPosBits(), Loaded.GetPosBits());
    }
    // as a vector (the flat path of the gix child vectors)
    TMOut MOut; ItemV.Save(MOut);
    TMIn MIn(MOut.GetBfAddr(), MOut.Len(), false);
    TVec<TItem> LoadedV; LoadedV.Load(MIn);
    ASSERT_EQ(ItemV.Len(), LoadedV.Len());
    for (int ItemN = 0; ItemN < ItemV.Len(); ItemN++) {
        EXPECT_EQ(ItemV[ItemN].GetRecId(), LoadedV[ItemN].GetRecId());
        EXPECT_EQ(ItemV[ItemN].GetPosBits(), LoadedV[ItemN].GetPosBits());
    }
    EXPECT_TRUE(LoadedV[3].IsWide());
    EXPECT_EQ(32767, LoadedV[3].GetPos(1));
    EXPECT_TRUE(LoadedV[1].IsNarrow());
    EXPECT_EQ(1023, LoadedV[1].GetPos(2));
}

// two words 1024 tokens apart: adjacent for the narrow layout, far apart for the wide one
TEST(PosWide, ItemIntersect)
{
    typedef TIndex::TQmGixItemPos TItem;
    int TotalDiff = 0;
    // narrow: token 0 and token 1024 are stored as 1 and 2
    {
        TItem A((uint64) 5); A.Add(TItem::GetPosByModulo(0, false), false);
        TItem B((uint64) 5); B.Add(TItem::GetPosByModulo(1024, false), false);
        EXPECT_FALSE(A.Intersect(B, 1, 1, TotalDiff).Empty());
    }
    // wide: 1 and 1025
    {
        TItem A((uint64) 5); A.Add(TItem::GetPosByModulo(0, true), true);
        TItem B((uint64) 5); B.Add(TItem::GetPosByModulo(1024, true), true);
        EXPECT_TRUE(A.Intersect(B, 1, 1, TotalDiff).Empty());
        EXPECT_TRUE(A.Intersect(B, 1, 1000, TotalDiff).Empty());
        EXPECT_TRUE(A.Intersect(B, -1000, TotalDiff).Empty());
        // the real distance still matches
        TItem R = A.Intersect(B, 1024, 1024, TotalDiff);
        ASSERT_EQ(1, R.GetPosLen());
        EXPECT_TRUE(R.IsWide());
        EXPECT_EQ(1025, R.GetPos(0));
        EXPECT_EQ(1024, TotalDiff);
    }
    // wide: adjacent words above position 1023, and the result keeps the layout
    {
        TItem A((uint64) 5); A.Add(20000, true); A.Add(20010, true);
        TItem B((uint64) 5); B.Add(20001, true); B.Add(20011, true);
        TItem R = A.Intersect(B, 1, 1, TotalDiff);
        ASSERT_EQ(2, R.GetPosLen());
        EXPECT_TRUE(R.IsWide());
        EXPECT_EQ(20001, R.GetPos(0));
        EXPECT_EQ(20011, R.GetPos(1));
        EXPECT_EQ(2, TotalDiff);
        // near, in the other order
        TItem RNear = B.Intersect(A, -1, TotalDiff);
        ASSERT_EQ(2, RNear.GetPosLen());
        EXPECT_EQ(20000, RNear.GetPos(0));
    }
    // wide: the wrap is at 32767
    {
        const int Mod = TItem::ModuloWide;
        TItem A((uint64) 5); A.Add(Mod - 1, true);
        TItem B((uint64) 5); B.Add(1, true);
        // 1 + Mod is 2 ahead of Mod - 1
        EXPECT_TRUE(A.Intersect(B, 1, 1, TotalDiff).Empty());
        TItem R = A.Intersect(B, 2, 2, TotalDiff);
        ASSERT_EQ(1, R.GetPosLen());
        EXPECT_TRUE(R.IsWide());
        EXPECT_EQ(1, R.GetPos(0));
        EXPECT_EQ(2, TotalDiff);
        EXPECT_FALSE(A.Intersect(B, -2, TotalDiff).Empty());
        EXPECT_TRUE(A.Intersect(B, -1, TotalDiff).Empty());
        // the narrow modulo plays no role for wide items
        TItem C((uint64) 5); C.Add(TItem::Modulo - 1, true);
        EXPECT_TRUE(C.Intersect(B, 2, 2, TotalDiff).Empty());
    }
    // items of different layouts never match
    {
        TItem A((uint64) 5); A.Add(10, false);
        TItem B((uint64) 5); B.Add(11, true);
        EXPECT_TRUE(A.Intersect(B, 1, 1, TotalDiff).Empty());
        EXPECT_TRUE(B.Intersect(A, -5, TotalDiff).Empty());
    }
}

// NEAR needs two positions: one occurrence of a word is not near itself, so "x near/5 x"
// only matches a text that has x twice
TEST(PosWide, ItemIntersectNearNotItself)
{
    typedef TIndex::TQmGixItemPos TItem;
    for (int WideN = 0; WideN <= 1; WideN++) {
        const bool WideP = WideN == 1;
        int TotalDiff = -1;
        TItem One((uint64) 5); One.Add(10, WideP);
        EXPECT_TRUE(One.Intersect(One, -5, TotalDiff).Empty());
        EXPECT_EQ(0, TotalDiff);
        // the word twice: each position is near the other one, and the result is in order
        TItem Two((uint64) 5); Two.Add(10, WideP); Two.Add(13, WideP);
        TItem R = Two.Intersect(Two, -5, TotalDiff);
        ASSERT_EQ(2, R.GetPosLen());
        EXPECT_EQ(10, R.GetPos(0));
        EXPECT_EQ(13, R.GetPos(1));
        EXPECT_EQ(6, TotalDiff);
        EXPECT_EQ(WideP, R.IsWide());
        EXPECT_TRUE(Two.Intersect(Two, -2, TotalDiff).Empty());
        // another word next to it is found on either side, as before
        TItem Other((uint64) 5); Other.Add(11, WideP);
        EXPECT_EQ(1, One.Intersect(Other, -1, TotalDiff).GetPosLen());
        EXPECT_EQ(1, Other.Intersect(One, -1, TotalDiff).GetPosLen());
        // NEXT never matched a distance of 0
        EXPECT_TRUE(One.Intersect(One, 1, 5, TotalDiff).Empty());
        // and a position is not matched with itself across the wrap (near/x with x at the modulo)
        EXPECT_TRUE(One.Intersect(One, -TItem::GetModulo(WideP), TotalDiff).Empty());
    }
}

// the false match of a long text: "alpha" and "beta" are 1024 words apart
TEST(PosWide, LongTextPhrase) { try {
    const TStr FPath = "./test/cpp/data/pos_wide_long_base/";
    for (int WideN = 0; WideN < 2; WideN++) {
        const bool WideP = WideN == 1;
        {
            PBase Base = PwNewBase(FPath, WideP);
            EXPECT_EQ(WideP, Base->GetIndex()->IsPosWide());
            EXPECT_FALSE(Base->GetIndex()->IsPosLayoutFixed());
            // alpha ... 1023 other words ... beta; "gamma delta" and "kappa lambda" are real
            // phrases, the second one across token 1023 (where the narrow positions wrap)
            PwAddArticle(Base, "long", PwText(1100, TPwWords().Add(0, "alpha").Add(1024, "beta")
                .Add(1050, "gamma").Add(1051, "delta").Add(1022, "kappa").Add(1023, "lambda")));
            // a short text with the phrase
            PwAddArticle(Base, "short", "this has alpha beta in it");
            EXPECT_TRUE(Base->GetIndex()->IsPosLayoutFixed());

            // the narrow layout also returns the long text, which does not contain the phrase
            EXPECT_EQ(WideP ? 1 : 2, PwPhrase(Base, "alpha beta")) << "wide " << WideP;
            EXPECT_EQ(WideP ? 1 : 2, PwPhrase(Base, "alpha beta", 5)) << "wide " << WideP;
            // the real phrases of the long text match in both
            EXPECT_EQ(1, PwPhrase(Base, "gamma delta"));
            EXPECT_EQ(1, PwPhrase(Base, "kappa lambda"));
            EXPECT_EQ(0, PwPhrase(Base, "delta gamma"));
            EXPECT_EQ(0, PwPhrase(Base, "lambda kappa"));
            // three words: "kappa lambda beta" is a real phrase of the long text (tokens 1022 to 1024)
            EXPECT_EQ(1, PwPhrase(Base, "kappa lambda beta"));
            EXPECT_EQ(0, PwPhrase(Base, "gamma delta alpha"));
            EXPECT_EQ(0, PwPhrase(Base, "beta kappa lambda"));

            // every stored item is in the layout of the index
            TVec<TIndex::TQmGixItemPos> ItemV; PwGetItemV(Base, "beta", ItemV);
            ASSERT_EQ(2, ItemV.Len());
            for (int ItemN = 0; ItemN < ItemV.Len(); ItemN++) { EXPECT_EQ(WideP, ItemV[ItemN].IsWide()); }
            EXPECT_EQ(WideP ? 1025 : 2, ItemV[0].GetPos(0));
        }
        TDir::DelNonEmptyDir(FPath);
    }
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }

// the wide layout wraps as well, after 32767 words
TEST(PosWide, WideWrap) { try {
    const TStr FPath = "./test/cpp/data/pos_wide_wrap_base/";
    {
        PBase Base = PwNewBase(FPath, true);
        // "kappa lambda" is a real phrase across token 32767, "alpha ... beta" are 32768 words apart
        PwAddArticle(Base, "huge", PwText(32800, TPwWords().Add(0, "alpha").Add(32768, "beta")
            .Add(32766, "kappa").Add(32767, "lambda").Add(1024, "omega")));
        EXPECT_EQ(1, PwPhrase(Base, "kappa lambda"));
        EXPECT_EQ(0, PwPhrase(Base, "lambda kappa"));
        // 1024 words apart is no longer a match
        EXPECT_EQ(0, PwPhrase(Base, "alpha omega"));
        // 32768 words apart is: the limit of this layout
        EXPECT_EQ(1, PwPhrase(Base, "alpha beta"));
    }
    TDir::DelNonEmptyDir(FPath);
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }

// a word with more positions than an item holds takes several items
TEST(PosWide, ManyMentions) { try {
    const TStr FPath = "./test/cpp/data/pos_wide_many_base/";
    for (int WideN = 0; WideN < 2; WideN++) {
        const bool WideP = WideN == 1;
        {
            PBase Base = PwNewBase(FPath, WideP);
            const uint64 RecId = PwAddArticle(Base, "many", "tesla one tesla two tesla three tesla four tesla motors");
            TVec<TIndex::TQmGixItemPos> ItemV; PwGetItemV(Base, "tesla", ItemV);
            if (WideP) {
                // (1, 3) (5, 7) (9)
                ASSERT_EQ(3, ItemV.Len());
                EXPECT_EQ(2, ItemV[0].GetPosLen());
                EXPECT_EQ(2, ItemV[1].GetPosLen());
                EXPECT_EQ(1, ItemV[2].GetPosLen());
                EXPECT_EQ(5, ItemV[1].GetPos(0));
                EXPECT_EQ(9, ItemV[2].GetPos(0));
            } else {
                // (1, 3, 5) (7, 9)
                ASSERT_EQ(2, ItemV.Len());
                EXPECT_EQ(3, ItemV[0].GetPosLen());
                EXPECT_EQ(2, ItemV[1].GetPosLen());
                EXPECT_EQ(7, ItemV[1].GetPos(0));
            }
            for (int ItemN = 0; ItemN < ItemV.Len(); ItemN++) {
                EXPECT_EQ(RecId, ItemV[ItemN].GetRecId());
                EXPECT_EQ(WideP, ItemV[ItemN].IsWide());
            }
            EXPECT_TRUE(ItemV.IsSorted());
            // the phrase matches whichever item holds the position
            EXPECT_EQ(1, PwPhrase(Base, "tesla one"));
            EXPECT_EQ(1, PwPhrase(Base, "tesla two"));
            EXPECT_EQ(1, PwPhrase(Base, "tesla three"));
            EXPECT_EQ(1, PwPhrase(Base, "tesla four"));
            EXPECT_EQ(1, PwPhrase(Base, "tesla motors"));
            EXPECT_EQ(1, PwPhrase(Base, "four tesla motors"));
            EXPECT_EQ(0, PwPhrase(Base, "motors tesla"));
            EXPECT_EQ(0, PwPhrase(Base, "one two"));
            EXPECT_EQ(1, PwPhrase(Base, "one two", 2));
        }
        TDir::DelNonEmptyDir(FPath);
    }
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }

// an update and a delete recompute the items of the old text in the layout of the index
TEST(PosWide, UpdateAndDelete) { try {
    const TStr FPath = "./test/cpp/data/pos_wide_update_base/";
    {
        PBase Base = PwNewBase(FPath, true);
        TWPt<TStore> ArticleStore = Base->GetStoreByStoreNm("Article");
        const uint64 RecId = PwAddArticle(Base, "upd", PwText(2100, TPwWords().Add(2000, "alpha").Add(2001, "beta")));
        const uint64 OtherRecId = PwAddArticle(Base, "other", PwText(2100, TPwWords().Add(50, "alpha").Add(51, "beta")));
        EXPECT_EQ(2, PwPhrase(Base, "alpha beta"));
        // beta moves four words on
        ArticleStore->SetFieldNmStr(RecId, "Body", PwText(2100, TPwWords().Add(2000, "alpha").Add(2005, "beta")));
        EXPECT_EQ(1, PwPhrase(Base, "alpha beta"));
        EXPECT_EQ(1, PwPhrase(Base, "alpha beta", 4));
        EXPECT_EQ(2, PwPhrase(Base, "alpha beta", 5));
        // the old position is gone from the postings
        TVec<TIndex::TQmGixItemPos> ItemV; PwGetItemV(Base, "beta", ItemV);
        ASSERT_EQ(2, ItemV.Len());
        EXPECT_EQ(RecId, ItemV[0].GetRecId());
        ASSERT_EQ(1, ItemV[0].GetPosLen());
        EXPECT_EQ(2006, ItemV[0].GetPos(0));
        // delete the record: its postings are removed, the other record stays
        TUInt64V DelRecIdV; DelRecIdV.Add(RecId);
        ArticleStore->DeleteRecs(DelRecIdV);
        EXPECT_EQ(1, PwPhrase(Base, "alpha beta", 5));
        PwGetItemV(Base, "beta", ItemV);
        ASSERT_EQ(1, ItemV.Len());
        EXPECT_EQ(OtherRecId, ItemV[0].GetRecId());
        PwGetItemV(Base, "alpha", ItemV);
        ASSERT_EQ(1, ItemV.Len());
        EXPECT_EQ(OtherRecId, ItemV[0].GetRecId());
    }
    TDir::DelNonEmptyDir(FPath);
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }

// an index with positions keeps its layout: it is read back from the positions
TEST(PosWide, LayoutIsKeptOnReopen) { try {
    const TStr FPath = "./test/cpp/data/pos_wide_reopen_base/";
    const TStr LongText = PwText(1100, TPwWords().Add(0, "alpha").Add(1024, "beta").Add(1050, "gamma").Add(1051, "delta"));
    for (int WideN = 0; WideN < 2; WideN++) {
        const bool WideP = WideN == 1;
        // build with the default tokenizer of the key, which is saved with the base
        {
            PBase Base = PwNewBase(FPath, WideP, false);
            PwAddArticle(Base, "long", LongText);
            EXPECT_EQ(WideP ? 0 : 1, PwPhrase(Base, "alpha beta"));
            TStorage::SaveBase(Base);
        }
        // reopen for update: the layout comes from the index, not from the caller
        {
            PBase Base = TStorage::LoadBase(FPath, faUpdate, PwIndexCacheSize, PwStoreCacheSize);
            EXPECT_EQ(WideP, Base->GetIndex()->IsPosWide());
            EXPECT_TRUE(Base->GetIndex()->IsPosLayoutFixed());
            // the other layout is refused, the same one is fine
            EXPECT_TRUE(PwSetPosWideThrows(Base, !WideP));
            EXPECT_FALSE(PwSetPosWideThrows(Base, WideP));
            EXPECT_EQ(WideP, Base->GetIndex()->IsPosWide());
            EXPECT_EQ(WideP ? 0 : 1, PwPhrase(Base, "alpha beta"));
            EXPECT_EQ(1, PwPhrase(Base, "gamma delta"));
            // new records are written in the layout of the index
            const uint64 NewRecId = PwAddArticle(Base, "second", LongText);
            EXPECT_EQ(WideP ? 0 : 2, PwPhrase(Base, "alpha beta"));
            EXPECT_EQ(2, PwPhrase(Base, "gamma delta"));
            TVec<TIndex::TQmGixItemPos> ItemV; PwGetItemV(Base, "beta", ItemV);
            ASSERT_EQ(2, ItemV.Len());
            for (int ItemN = 0; ItemN < ItemV.Len(); ItemN++) { EXPECT_EQ(WideP, ItemV[ItemN].IsWide()); }
            // and a delete finds the items of a record that an earlier run added
            TUInt64V DelRecIdV; DelRecIdV.Add(Base->GetStoreByStoreNm("Article")->GetRecId("long")); DelRecIdV.Add(NewRecId);
            Base->GetStoreByStoreNm("Article")->DeleteRecs(DelRecIdV);
            PwGetItemV(Base, "beta", ItemV);
            EXPECT_EQ(0, ItemV.Len());
            PwAddArticle(Base, "third", LongText);
            TStorage::SaveBase(Base);
        }
        // read-only
        {
            PBase Base = TStorage::LoadBase(FPath, faRdOnly, PwIndexCacheSize, PwStoreCacheSize);
            EXPECT_EQ(WideP, Base->GetIndex()->IsPosWide());
            EXPECT_TRUE(Base->GetIndex()->IsPosLayoutFixed());
            EXPECT_EQ(WideP ? 0 : 1, PwPhrase(Base, "alpha beta"));
            EXPECT_EQ(1, PwPhrase(Base, "gamma delta"));
        }
        TDir::DelNonEmptyDir(FPath);
    }
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }

// an index without positions takes the layout it is given, also after a reopen
TEST(PosWide, EmptyIndexCanSwitch) { try {
    const TStr FPath = "./test/cpp/data/pos_wide_empty_base/";
    {
        PBase Base = PwNewBase(FPath, false, false);
        EXPECT_FALSE(Base->GetIndex()->IsPosLayoutFixed());
        // back and forth while there is nothing in it
        Base->GetIndex()->SetPosWide(true);
        Base->GetIndex()->SetPosWide(false);
        EXPECT_FALSE(Base->GetIndex()->IsPosWide());
        TStorage::SaveBase(Base);
    }
    {
        PBase Base = TStorage::LoadBase(FPath, faUpdate, PwIndexCacheSize, PwStoreCacheSize);
        EXPECT_FALSE(Base->GetIndex()->IsPosWide());
        EXPECT_FALSE(Base->GetIndex()->IsPosLayoutFixed());
        Base->GetIndex()->SetPosWide(true);
        PwAddArticle(Base, "long", PwText(1100, TPwWords().Add(0, "alpha").Add(1024, "beta")));
        EXPECT_TRUE(Base->GetIndex()->IsPosLayoutFixed());
        EXPECT_TRUE(PwSetPosWideThrows(Base, false));
        EXPECT_EQ(0, PwPhrase(Base, "alpha beta"));
        TStorage::SaveBase(Base);
    }
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, PwIndexCacheSize, PwStoreCacheSize);
        EXPECT_TRUE(Base->GetIndex()->IsPosWide());
        EXPECT_EQ(0, PwPhrase(Base, "alpha beta"));
    }
    TDir::DelNonEmptyDir(FPath);
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }
