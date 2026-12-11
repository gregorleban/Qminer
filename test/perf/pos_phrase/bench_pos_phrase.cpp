/* Copyright (C) Event Registry d.o.o. - All Rights Reserved
 * Unauthorized copying of this file, via any medium is strictly prohibited
 * Proprietary and confidential
 */

// Benchmark of the phrase search on the positional index (TIndex::DoQueryPos).
//
// It builds a base with generated articles that look like an index without stop words: "the",
// "of", "and", "to", "in" ... are in almost every article, many times. A phrase is matched word by
// word from the left, so for a phrase such as "in the wake of" the work is set by the first two
// words, and nearly all of it is for articles that the rare word ("wake") drops afterwards. The
// change of 2026-12-09 first keeps the articles that have the rarest word when that word stands
// third or later and is at least twice as rare as the first two.
//
// The benchmark times phrases where the change applies and phrases where it does not (two words,
// the rare word first or second, all words frequent), in both position layouts. It only uses
// public calls, so the same file builds before and after the change: run it with both builds and
// compare the lines (the "check" value is the same when the results are the same).
//
// The file is compiled into the test binary of test/cpp (CMakeLists.txt there takes test/perf/*/bench_*.cpp).
// Skipped unless QM_BENCH is set. QM_BENCH_ARTICLES is the number of articles (default 50000).
// QM_BENCH_PHRASES replaces the phrases that are timed: phrases of the words of BenchWords, with ; between them:
//   set QM_BENCH=1 && tests.exe --gtest_filter=PerfBenchPosPhrase.*

#include <qminer.h>
#include <qminer_storage.h>
#include "gtest/gtest.h"

#include <algorithm>
#include <chrono>
#include <vector>

using namespace TQm;

namespace {

bool PhraseBenchEnabled() { return getenv("QM_BENCH") != NULL; }

int GetPhraseBenchArticles() {
    const char* ValStr = getenv("QM_BENCH_ARTICLES");
    const int Articles = (ValStr == NULL) ? 0 : atoi(ValStr);
    return Articles > 0 ? Articles : 50000;
}

double GetNowMSec() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

const char* PhraseBenchSchemaStr =
    "[{ \"name\": \"Article\","
    "   \"fields\": [ { \"name\": \"URI\", \"type\": \"string\", \"primary\": true },"
    "                 { \"name\": \"Body\", \"type\": \"string\", \"store\": \"cache\" } ],"
    "   \"keys\": [ { \"field\": \"Body\", \"type\": \"text_position\" } ],"
    "   \"options\": { \"type\": \"paged\" }"
    "}]";

// splits on spaces. The base is never loaded again, so the tokenizer needs no serialized form
class TPhraseBenchTokenizer : public TTokenizer {
public:
    static PTokenizer New() { return new TPhraseBenchTokenizer; }
    void Save(TSOut& SOut) const { }
    void GetTokens(const PSIn& SIn, TStrV& TokenV) const {
        TChA ChA; TChA LnChA;
        while (SIn->GetNextLn(LnChA)) { ChA += LnChA; ChA += ' '; }
        GetTokens(TStr(ChA), TokenV);
    }
    void GetTokens(const TStr& Text, TStrV& TokenV) const {
        Text.SplitOnAllCh(' ', TokenV);
    }
};

// a word and the share of the words of a text that it takes
struct TBenchWord { const char* Word; double Share; };

// roughly the shares of the most frequent English words, then the words of the phrases: a few of
// medium frequency and two rare ones. The rest of a text is filler words
const TBenchWord BenchWords[] = {
    { "the", 0.060 }, { "of", 0.030 }, { "and", 0.027 }, { "to", 0.026 }, { "a", 0.023 }, { "in", 0.021 },
    { "is", 0.010 }, { "that", 0.010 }, { "for", 0.009 }, { "it", 0.009 }, { "as", 0.008 }, { "was", 0.008 },
    { "with", 0.007 }, { "on", 0.007 }, { "at", 0.005 }, { "by", 0.005 }, { "one", 0.003 },
    { "other", 0.0015 }, { "year", 0.0010 }, { "day", 0.0008 }, { "end", 0.0006 }, { "hand", 0.0002 },
    { "wake", 0.00004 }, { "summit", 0.00001 }
};
const int BenchWordCount = sizeof(BenchWords) / sizeof(BenchWords[0]);

// phrases that are put in the texts as a whole, so that the searches find something
const char* BenchPlantedPhrases[] = { "in the wake of", "of the summit", "at the end of the day",
    "to the end of the year", "on the other hand", "one of the" };
const int BenchPlantedPhraseCount = sizeof(BenchPlantedPhrases) / sizeof(BenchPlantedPhrases[0]);
// the chance that a word of a text is replaced by one of the phrases: one phrase in six to seven articles
const double BenchPlantedShare = 0.0004;

// The phrases that are timed. The ones that the change does not apply to come first. A search copies the lists of its words, so its
// time depends on what the searches before it left in the heap: timed after the phrases that the change
// makes faster, these looked about 1 ms slower with the change, and timed alone they were the same
const char* BenchQueries[] = {
    // two words, the rare word first or second, or every word frequent
    "summit of the", "wake of the", "the wake of", "one of the", "it is in the", "of the and", "of the",
    // the first two words are frequent and a later one is rare
    "in the wake of", "of the summit", "on the other hand", "at the end of the day", "to the end of the year",
    "and in the wake of the summit"
};
const int BenchQueryCount = sizeof(BenchQueries) / sizeof(BenchQueries[0]);

// the phrases to time: the ones of QM_BENCH_PHRASES, or BenchQueries
void GetBenchQueryV(TStrV& QueryV) {
    QueryV.Clr();
    const char* ValStr = getenv("QM_BENCH_PHRASES");
    if (ValStr != NULL && *ValStr != 0) {
        TStrV PartV; TStr(ValStr).SplitOnAllCh(';', PartV);
        for (int PartN = 0; PartN < PartV.Len(); PartN++) {
            const TStr Phrase = PartV[PartN].GetTrunc();
            if (!Phrase.Empty()) { QueryV.Add(Phrase); }
        }
    }
    if (QueryV.Empty()) {
        for (int QueryN = 0; QueryN < BenchQueryCount; QueryN++) { QueryV.Add(BenchQueries[QueryN]); }
    }
}

class TPhraseBenchData {
public:
    PBase Base;
    int KeyId;
    uint64 Words;
    double BuildSec;

    TPhraseBenchData(const TStr& FPath, const bool& WideP, const int& Articles) : Words(0), BuildSec(0.0) {
        if (TDir::Exists(FPath)) { TDir::DelNonEmptyDir(FPath); }
        TDir::GenDir(FPath);
        // as the other tests of this folder do: run with the Qminer repo layout under the working directory
        if (!TUnicodeDef::IsDef()) { TUnicodeDef::Load("./src/glib/bin/UnicodeDef.Bin"); }
        if (!TQm::TEnv::IsInit()) { TQm::TEnv::Init(); }
        // the cache holds every list: the benchmark measures the matching, not the disk
        Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(PhraseBenchSchemaStr), (uint64)2048 * TInt::Mega, (uint64)256 * TInt::Mega, true);
        const PIndexVoc IndexVoc = Base->GetIndexVoc();
        const TWPt<TStore> Store = Base->GetStoreByStoreNm("Article");
        KeyId = IndexVoc->GetKeyId(Store->GetStoreId(), "Body");
        IndexVoc->PutTokenizer(KeyId, TPhraseBenchTokenizer::New());
        Base->GetIndex()->SetPosWide(WideP);

        // cumulative shares, to pick a word with one random number
        std::vector<double> CumShareV;
        double CumShare = 0.0;
        for (int WordN = 0; WordN < BenchWordCount; WordN++) { CumShare += BenchWords[WordN].Share; CumShareV.push_back(CumShare); }
        const double PlantedLimit = CumShare + BenchPlantedShare;
        // the filler words: 20000 of them, the first ones much more frequent than the last
        const int Fillers = 20000;
        TStrV FillerV(Fillers, 0);
        for (int FillerN = 0; FillerN < Fillers; FillerN++) { FillerV.Add(TStr::Fmt("w%d", FillerN)); }

        const double StartMSec = GetNowMSec();
        TRnd Rnd(17);
        TChA BodyChA;
        for (int ArtN = 0; ArtN < Articles; ArtN++) {
            // 100 to 700 words: shorter than the 1023 positions of the narrow layout, so no position wraps
            const int Len = 100 + Rnd.GetUniDevInt(601);
            BodyChA.Clr();
            int ArtWords = 0;
            while (ArtWords < Len) {
                if (ArtWords > 0) { BodyChA += ' '; }
                const double Val = Rnd.GetUniDev();
                if (Val < CumShare) {
                    const int WordN = (int)(std::lower_bound(CumShareV.begin(), CumShareV.end(), Val) - CumShareV.begin());
                    BodyChA += BenchWords[MIN(WordN, BenchWordCount - 1)].Word; ArtWords++;
                }
                else if (Val < PlantedLimit) {
                    const char* Phrase = BenchPlantedPhrases[Rnd.GetUniDevInt(BenchPlantedPhraseCount)];
                    BodyChA += Phrase;
                    ArtWords++;
                    for (const char* Ch = Phrase; *Ch != 0; Ch++) { if (*Ch == ' ') { ArtWords++; } }
                }
                else {
                    const double FillerVal = Rnd.GetUniDev();
                    BodyChA += FillerV[(int)(Fillers * FillerVal * FillerVal * FillerVal)]; ArtWords++;
                }
            }
            PJsonVal ArtVal = TJsonVal::NewObj();
            ArtVal->AddToObj("URI", TStr::Fmt("art%d", ArtN));
            ArtVal->AddToObj("Body", TStr(BodyChA));
            Store->AddRec(ArtVal);
            Words += ArtWords;
        }
        BuildSec = (GetNowMSec() - StartMSec) / 1000.0;
    }

    // the ids of the words of a phrase; false when the texts don't have one of them
    bool GetWordIdV(const TStr& Phrase, TUInt64V& WordIdV) const {
        TStrV WordV; Phrase.SplitOnAllCh(' ', WordV);
        WordIdV.Clr();
        for (int WordN = 0; WordN < WordV.Len(); WordN++) {
            if (!Base->GetIndexVoc()->IsWordStr(KeyId, WordV[WordN])) { return false; }
            WordIdV.Add(Base->GetIndexVoc()->GetWordId(KeyId, WordV[WordN]));
        }
        return true;
    }
};

// the rule of the change, from the number of items of each word: the place of the word that picks the
// records first, -1 when the phrase is matched from the left as before
int GetRareWordN(const TIntV& ItemsV) {
    if (ItemsV.Len() <= 2) { return -1; }
    int MinWordN = 0;
    for (int WordN = 1; WordN < ItemsV.Len(); WordN++) { if (ItemsV[WordN] < ItemsV[MinWordN]) { MinWordN = WordN; } }
    return (MinWordN >= 2 && 2 * (int64)ItemsV[MinWordN] <= (int64)MIN(ItemsV[0], ItemsV[1])) ? MinWordN : -1;
}

} // namespace

TEST(PerfBenchPosPhrase, PhraseSearch) {
    if (!PhraseBenchEnabled()) { GTEST_SKIP() << "set QM_BENCH=1 to run"; }
    const int Articles = GetPhraseBenchArticles();
    TStrV QueryV; GetBenchQueryV(QueryV);
    for (int WideN = 0; WideN <= 1; WideN++) {
        const bool WideP = (WideN == 1);
        const TStr FPath = WideP ? "./bench_pos_phrase_wide/" : "./bench_pos_phrase/";
        const int PosBits = TIndex::GetPosBits(WideP);
        try {
            TPhraseBenchData Data(FPath, WideP, Articles);
            printf("[bench] PosPhrase %d-bit: %d articles, %.1f M words, built in %.1f s\n", PosBits, Articles, Data.Words / 1e6, Data.BuildSec);
            for (int QueryN = 0; QueryN < QueryV.Len(); QueryN++) {
                const TStr Phrase = QueryV[QueryN];
                TUInt64V WordIdV;
                ASSERT_TRUE(Data.GetWordIdV(Phrase, WordIdV)) << Phrase.CStr();
                // the words follow each other: every distance is exactly 1
                TIntV MinDiffV, MaxDiffV;
                for (int WordN = 1; WordN < WordIdV.Len(); WordN++) { MinDiffV.Add(1); MaxDiffV.Add(1); }
                // the number of items of each word and the number of articles that have it
                TIntV ItemsV; TChA ItemsChA;
                for (int WordN = 0; WordN < WordIdV.Len(); WordN++) {
                    TVec<TIndex::TQmGixItemPos> ItemV;
                    Data.Base->GetIndex()->GetPosItemV(Data.KeyId, WordIdV[WordN], ItemV);
                    ItemsV.Add(ItemV.Len());
                    if (WordN > 0) { ItemsChA += '/'; }
                    ItemsChA += TInt::GetStr(ItemV.Len());
                }
                const int RareWordN = GetRareWordN(ItemsV);

                const TQueryItem QueryItem(Data.Base, "Article", "Body", WordIdV, MinDiffV, MaxDiffV);
                // a first search that is not timed, then at least 7 searches and at least half a second
                int Recs = 0; uint64 Check = 0;
                {
                    PRecSet RecSet = Data.Base->Search(QueryItem);
                    Recs = RecSet->GetRecs();
                    for (int RecN = 0; RecN < Recs; RecN++) { Check += RecSet->GetRecId(RecN) * 31 + (uint64)RecSet->GetRecFq(RecN); }
                }
                std::vector<double> MSecV;
                double TotalMSec = 0.0;
                while (MSecV.size() < 200 && (MSecV.size() < 7 || TotalMSec < 500.0)) {
                    const double StartMSec = GetNowMSec();
                    PRecSet RecSet = Data.Base->Search(QueryItem);
                    const double MSec = GetNowMSec() - StartMSec;
                    ASSERT_EQ(Recs, RecSet->GetRecs());
                    MSecV.push_back(MSec); TotalMSec += MSec;
                }
                std::sort(MSecV.begin(), MSecV.end());
                printf("[bench] PosPhrase %d-bit | %s | items %s | rare word %s | %d recs | min %.3f ms | median %.3f ms | %d runs | check %llu\n",
                    PosBits, Phrase.CStr(), ItemsChA.CStr(), RareWordN == -1 ? "-" : TInt::GetStr(RareWordN + 1).CStr(), Recs,
                    MSecV.front(), MSecV[MSecV.size() / 2], (int)MSecV.size(), (unsigned long long)Check);
            }
        }
        catch (const PExcept& Except) {
            FAIL() << Except->GetMsgStr().CStr();
        }
        // the base is closed: remove its files
        if (TDir::Exists(FPath)) { TDir::DelNonEmptyDir(FPath); }
    }
}
