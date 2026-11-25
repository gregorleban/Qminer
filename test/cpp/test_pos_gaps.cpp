/* Copyright (C) Event Registry d.o.o. - All Rights Reserved
 * Unauthorized copying of this file, via any medium is strictly prohibited
 * Proprietary and confidential
 */

#include <qminer.h>
#include <qminer_storage.h>

#include "gtest/gtest.h"

using namespace TQm;
using namespace TQm::TStorage;

// Tests for position gaps: a tokenizer that keeps the positions of the words it
// drops (stop words, filtered tokens) returns one "" token per skipped position.
// The index advances the position for it but indexes nothing, and a phrase can ask
// for the exact distance between its words (a minimum next to the maximum).

namespace {

static const uint64 PgStoreCacheSize = 100 * TInt::Mega;
static const uint64 PgIndexCacheSize = 100 * TInt::Mega;

static const char* PosGapSchemaStr =
    "[{ \"name\": \"Article\","
    "   \"fields\": [ { \"name\": \"URI\", \"type\": \"string\", \"primary\": true },"
    "                 { \"name\": \"Title\", \"type\": \"string\", \"store\": \"cache\" },"
    "                 { \"name\": \"Body\", \"type\": \"string\", \"store\": \"cache\" } ],"
    "   \"keys\": [ { \"field\": \"Title\", \"type\": \"text\" },"
    "               { \"field\": \"Body\", \"type\": \"text_position\" } ],"
    "   \"options\": { \"type\": \"paged\" }"
    "}]";

// splits on spaces and lowercases; a "_" is a dropped word that keeps its position
class TGapTestTokenizer : public TTokenizer {
public:
    static PTokenizer New() { return new TGapTestTokenizer; }
    // the tests never load the base, so the tokenizer needs no serialized form
    void Save(TSOut& SOut) const { }
    void GetTokens(const PSIn& SIn, TStrV& TokenV) const {
        TChA ChA; TChA LnChA;
        while (SIn->GetNextLn(LnChA)) { ChA += LnChA; ChA += ' '; }
        GetTokens(TStr(ChA), TokenV);
    }
    void GetTokens(const TStr& Text, TStrV& TokenV) const {
        TStrV PartV; Text.SplitOnAllCh(' ', PartV);
        TokenV.Clr();
        for (int PartN = 0; PartN < PartV.Len(); PartN++) {
            TokenV.Add(PartV[PartN] == "_" ? TStr() : PartV[PartN].GetLc());
        }
    }
};

static void PgInitEnv() {
    if (!TUnicodeDef::IsDef()) { TUnicodeDef::Load("./src/glib/bin/UnicodeDef.Bin"); }
    if (!TQm::TEnv::IsInit()) { TQm::TEnv::Init(); }
}

static PJsonVal PgArticle(const TStr& Uri, const TStr& Text) {
    PJsonVal ArtVal = TJsonVal::NewObj();
    ArtVal->AddToObj("URI", Uri);
    ArtVal->AddToObj("Title", Text);
    ArtVal->AddToObj("Body", Text);
    return ArtVal;
}

// records whose Body has the words at the given distances (empty MinDiffV = 1)
static int PgSearchPos(const PBase& Base, const TWPt<TStore>& Store, const TStr& WordsStr,
        const TIntV& MinDiffV, const TIntV& MaxDiffV) {
    const int KeyId = Base->GetIndexVoc()->GetKeyId(Store->GetStoreId(), "Body");
    TStrV WordV; WordsStr.SplitOnAllCh(' ', WordV);
    TUInt64V WordIdV;
    for (int WordN = 0; WordN < WordV.Len(); WordN++) {
        if (!Base->GetIndexVoc()->IsWordStr(KeyId, WordV[WordN])) { return 0; }
        WordIdV.Add(Base->GetIndexVoc()->GetWordId(KeyId, WordV[WordN]));
    }
    return (int) Base->GetIndex()->SearchTextPos(Base, KeyId, WordIdV, MinDiffV, MaxDiffV)->GetRecs();
}

static TIntV PgIntV(const int& Val) { TIntV ValV; ValV.Add(Val); return ValV; }

} // namespace

// the minimum distance of a forward match, also across the modulo wrap
TEST(PosGaps, ItemPosIntersectMinDiff)
{
    const int Modulo = TIndex::TQmGixItemPos::Modulo;
    TIndex::TQmGixItemPos A((uint64)3); A.Add(10);
    TIndex::TQmGixItemPos B((uint64)3); B.Add(12);
    int TotalDiff = 0;
    // exactly 2 apart
    EXPECT_EQ(1, A.Intersect(B, 2, 2, TotalDiff).GetPosLen());
    EXPECT_EQ(2, TotalDiff);
    EXPECT_EQ(0, A.Intersect(B, 3, 3, TotalDiff).GetPosLen());
    EXPECT_EQ(0, A.Intersect(B, 1, 1, TotalDiff).GetPosLen());
    // the 3-argument form is the old window [1, MaxDiff]
    EXPECT_EQ(1, A.Intersect(B, 2, TotalDiff).GetPosLen());
    EXPECT_EQ(0, A.Intersect(B, 1, TotalDiff).GetPosLen());
    // NEAR ignores the minimum
    EXPECT_EQ(1, A.Intersect(B, 5, -2, TotalDiff).GetPosLen());
    // across the wrap: Modulo-1 -> 1 is 2 positions
    TIndex::TQmGixItemPos C((uint64)3); C.Add(Modulo - 1);
    TIndex::TQmGixItemPos D((uint64)3); D.Add(1);
    EXPECT_EQ(1, C.Intersect(D, 2, 2, TotalDiff).GetPosLen());
    EXPECT_EQ(0, C.Intersect(D, 3, 3, TotalDiff).GetPosLen());
    EXPECT_EQ(0, C.Intersect(D, 1, 1, TotalDiff).GetPosLen());
}

TEST(PosGaps, IndexSearchAndDeleteWithGaps) { try {
    const TStr FPath = "./test/cpp/data/pos_gaps_base/";
    if (TDir::Exists(FPath)) { TDir::DelNonEmptyDir(FPath); }
    TDir::GenDir(FPath);
    PgInitEnv();
    {
        PBase Base = NewBase(FPath, TJsonVal::GetValFromStr(PosGapSchemaStr), PgIndexCacheSize, PgStoreCacheSize, true);
        TWPt<TStore> ArticleStore = Base->GetStoreByStoreNm("Article");
        const PIndexVoc IndexVoc = Base->GetIndexVoc();
        const int TitleKeyId = IndexVoc->GetKeyId(ArticleStore->GetStoreId(), "Title");
        const int BodyKeyId = IndexVoc->GetKeyId(ArticleStore->GetStoreId(), "Body");
        IndexVoc->PutTokenizer(TitleKeyId, TGapTestTokenizer::New());
        IndexVoc->PutTokenizer(BodyKeyId, TGapTestTokenizer::New());

        // "bank of america" with the stop word gap, tokenized by the key tokenizer
        const uint64 GapRecId = ArticleStore->AddRec(PgArticle("gap", "bank _ america"));
        // the same text with precomputed tokens (the kafka ingest path)
        PJsonVal TokArtVal = PgArticle("tokens", "bank _ america");
        TStrV TokV; TokV.Add("bank"); TokV.Add(""); TokV.Add("america");
        TokArtVal->AddToObj("$TitleTokens", TJsonVal::NewArr(TokV));
        TokArtVal->AddToObj("$BodyTokens", TJsonVal::NewArr(TokV));
        ArticleStore->AddRec(TokArtVal);
        // adjacent, and three dropped words between them
        ArticleStore->AddRec(PgArticle("adjacent", "bank america"));
        ArticleStore->AddRec(PgArticle("break", "bank _ _ _ america"));

        // the gap is never a word
        EXPECT_FALSE(IndexVoc->IsWordStr(TitleKeyId, ""));
        EXPECT_FALSE(IndexVoc->IsWordStr(BodyKeyId, ""));
        EXPECT_EQ(2, (int) IndexVoc->GetWords(BodyKeyId));
        EXPECT_EQ(2, (int) IndexVoc->GetWords(TitleKeyId));

        // exact distances
        EXPECT_EQ(2, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(2), PgIntV(2)));
        EXPECT_EQ(1, PgSearchPos(Base, ArticleStore, "bank america", TIntV(), PgIntV(1)));
        EXPECT_EQ(1, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(4), PgIntV(4)));
        // a window
        EXPECT_EQ(3, PgSearchPos(Base, ArticleStore, "bank america", TIntV(), PgIntV(2)));
        EXPECT_EQ(3, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(2), PgIntV(5)));
        EXPECT_EQ(1, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(3), PgIntV(5)));

        // a query string is tokenized by the key tokenizer: its gaps ask for the exact distance
        EXPECT_EQ(2, (int) Base->Search(TQueryItem(Base, "Article", "Body", "bank _ america", 1))->GetRecs());
        EXPECT_EQ(1, (int) Base->Search(TQueryItem(Base, "Article", "Body", "bank america", 1))->GetRecs());
        EXPECT_EQ(1, (int) Base->Search(TQueryItem(Base, "Article", "Body", "bank _ _ _ america", 1))->GetRecs());
        // and a wider window shifts by the gaps: [2, 3]
        EXPECT_EQ(2, (int) Base->Search(TQueryItem(Base, "Article", "Body", "bank _ america", 2))->GetRecs());
        // the min/max query item
        {
            TUInt64V WordIdV; WordIdV.Add(IndexVoc->GetWordId(BodyKeyId, "bank")); WordIdV.Add(IndexVoc->GetWordId(BodyKeyId, "america"));
            EXPECT_EQ(1, (int) Base->Search(TQueryItem(Base, "Article", "Body", WordIdV, PgIntV(4), PgIntV(4)))->GetRecs());
        }
        // the text key ignores the gaps
        EXPECT_EQ(4, (int) Base->GetIndex()->SearchGix(Base, TitleKeyId, IndexVoc->GetWordId(TitleKeyId, "america"))->GetRecs());

        // deleting re-tokenizes the stored text: the positions must match the indexed ones
        TUInt64V DelRecIdV; DelRecIdV.Add(GapRecId);
        ArticleStore->DeleteRecs(DelRecIdV);
        EXPECT_EQ(1, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(2), PgIntV(2)));
        EXPECT_EQ(3, (int) Base->GetIndex()->SearchGix(Base, TitleKeyId, IndexVoc->GetWordId(TitleKeyId, "america"))->GetRecs());
        // the deleted record is gone from the postings themselves, not only filtered out
        TVec<TIndex::TQmGixItemPos> ItemV;
        Base->GetIndex()->GetPosItemV(BodyKeyId, IndexVoc->GetWordId(BodyKeyId, "america"), ItemV);
        for (int ItemN = 0; ItemN < ItemV.Len(); ItemN++) {
            EXPECT_NE(GapRecId, (uint64) ItemV[ItemN].GetRecId());
        }
    }
    TDir::DelNonEmptyDir(FPath);
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }

namespace {

// a base whose Title (text) and Body (text_position) keys use TGapTestTokenizer
static PBase PgNewGapBase(const TStr& FPath) {
    if (TDir::Exists(FPath)) { TDir::DelNonEmptyDir(FPath); }
    TDir::GenDir(FPath);
    PgInitEnv();
    PBase Base = NewBase(FPath, TJsonVal::GetValFromStr(PosGapSchemaStr), PgIndexCacheSize, PgStoreCacheSize, true);
    TWPt<TStore> ArticleStore = Base->GetStoreByStoreNm("Article");
    const PIndexVoc IndexVoc = Base->GetIndexVoc();
    IndexVoc->PutTokenizer(IndexVoc->GetKeyId(ArticleStore->GetStoreId(), "Title"), TGapTestTokenizer::New());
    IndexVoc->PutTokenizer(IndexVoc->GetKeyId(ArticleStore->GetStoreId(), "Body"), TGapTestTokenizer::New());
    return Base;
}

} // namespace

// an update deletes the positions of the old text (re-tokenized with its gaps) and indexes the new ones
TEST(PosGaps, UpdateMovesThePositions) { try {
    const TStr FPath = "./test/cpp/data/pos_gaps_update_base/";
    {
        PBase Base = PgNewGapBase(FPath);
        TWPt<TStore> ArticleStore = Base->GetStoreByStoreNm("Article");
        const PIndexVoc IndexVoc = Base->GetIndexVoc();
        const int BodyKeyId = IndexVoc->GetKeyId(ArticleStore->GetStoreId(), "Body");

        const uint64 RecId = ArticleStore->AddRec(PgArticle("upd", "bank _ america"));
        EXPECT_EQ(1, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(2), PgIntV(2)));
        // three dropped words instead of one: america moves from position 2 to 4
        ArticleStore->SetFieldNmStr(RecId, "Body", "bank _ _ _ america");
        EXPECT_EQ(0, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(2), PgIntV(2)));
        EXPECT_EQ(1, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(4), PgIntV(4)));
        // the old position is gone from the postings, not only out of reach of the query
        TVec<TIndex::TQmGixItemPos> ItemV;
        Base->GetIndex()->GetPosItemV(BodyKeyId, IndexVoc->GetWordId(BodyKeyId, "america"), ItemV);
        ASSERT_EQ(1, ItemV.Len());
        EXPECT_EQ(RecId, (uint64) ItemV[0].GetRecId());
        ASSERT_EQ(1, ItemV[0].GetPosLen());
        EXPECT_EQ(TIndex::TQmGixItemPos::GetPosByModulo(4), ItemV[0].GetPos(0));
        // and back to adjacent words
        ArticleStore->SetFieldNmStr(RecId, "Body", "bank america");
        EXPECT_EQ(0, PgSearchPos(Base, ArticleStore, "bank america", PgIntV(4), PgIntV(4)));
        EXPECT_EQ(1, PgSearchPos(Base, ArticleStore, "bank america", TIntV(), PgIntV(1)));
        Base->GetIndex()->GetPosItemV(BodyKeyId, IndexVoc->GetWordId(BodyKeyId, "america"), ItemV);
        ASSERT_EQ(1, ItemV.Len());
        ASSERT_EQ(1, ItemV[0].GetPosLen());
        EXPECT_EQ(TIndex::TQmGixItemPos::GetPosByModulo(1), ItemV[0].GetPos(0));
        // the gaps never became words, also not through the updates
        EXPECT_FALSE(IndexVoc->IsWordStr(BodyKeyId, ""));
    }
    TDir::DelNonEmptyDir(FPath);
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }

// a query string's gaps: the word ids it maps to, the gaps at its ends, NEAR, the json query and a text key
TEST(PosGaps, QueryStringGaps) { try {
    const TStr FPath = "./test/cpp/data/pos_gaps_query_base/";
    {
        PBase Base = PgNewGapBase(FPath);
        TWPt<TStore> ArticleStore = Base->GetStoreByStoreNm("Article");
        const PIndexVoc IndexVoc = Base->GetIndexVoc();
        const int BodyKeyId = IndexVoc->GetKeyId(ArticleStore->GetStoreId(), "Body");
        ArticleStore->AddRec(PgArticle("gap", "bank _ america"));
        ArticleStore->AddRec(PgArticle("adjacent", "bank america"));
        ArticleStore->AddRec(PgArticle("break", "bank _ _ _ america"));
        ArticleStore->AddRec(PgArticle("reverse", "america _ bank"));

        // "" is the gap, an unknown word stays TUInt64::Mx
        EXPECT_TRUE(TIndexVoc::IsPosGapStr(""));
        EXPECT_FALSE(TIndexVoc::IsPosGapStr("bank"));
        TUInt64V WordIdV; IndexVoc->GetWordIdV(BodyKeyId, "bank _ zzz", WordIdV);
        ASSERT_EQ(3, WordIdV.Len());
        EXPECT_EQ(IndexVoc->GetWordId(BodyKeyId, "bank"), (uint64) WordIdV[0]);
        EXPECT_EQ(TIndexVoc::PosGapWordId, (uint64) WordIdV[1]);
        EXPECT_EQ((uint64) TUInt64::Mx, (uint64) WordIdV[2]);

        // gaps before the first or after the last word don't matter
        EXPECT_EQ(1, (int) Base->Search(TQueryItem(Base, "Article", "Body", "_ bank _ america _", 1))->GetRecs());
        // NEAR: the gap widens the window to 2 on both sides (the reverse order included)
        EXPECT_EQ(1, (int) Base->Search(TQueryItem(Base, "Article", "Body", "bank america", -1))->GetRecs());
        EXPECT_EQ(3, (int) Base->Search(TQueryItem(Base, "Article", "Body", "bank _ america", -1))->GetRecs());
        // the json query language: "$diff" 2 with one gap is the forward window [2, 3]
        EXPECT_EQ(1, (int) Base->Search(TStr("{\"$from\":\"Article\",\"Body\":{\"$str\":\"bank _ america\",\"$diff\":2}}"))->GetRecs());
        EXPECT_EQ(2, (int) Base->Search(TStr("{\"$from\":\"Article\",\"Body\":{\"$str\":\"bank america\",\"$diff\":2}}"))->GetRecs());
        // "$diff" 0 matches nothing, with gaps as without them (shifted by the gap it was a NEAR window of 1,
        // which matched the adjacent words)
        EXPECT_EQ(0, (int) Base->Search(TStr("{\"$from\":\"Article\",\"Body\":{\"$str\":\"bank america\",\"$diff\":0}}"))->GetRecs());
        EXPECT_EQ(0, (int) Base->Search(TStr("{\"$from\":\"Article\",\"Body\":{\"$str\":\"bank _ america\",\"$diff\":0}}"))->GetRecs());
        // a text key has no positions: the words of the query must all be there, the gaps are not words
        EXPECT_EQ(4, (int) Base->Search(TQueryItem(Base, "Article", "Title", "bank _ america", oqctEqual))->GetRecs());
    }
    TDir::DelNonEmptyDir(FPath);
} catch (PExcept E) { FAIL() << E->GetMsgStr().CStr(); } }
