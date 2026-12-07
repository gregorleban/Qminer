/* Copyright (C) Event Registry d.o.o. - All Rights Reserved
 * Unauthorized copying of this file, via any medium is strictly prohibited
 * Proprietary and confidential
 */

// Regression tests for the storage-layer fixes (2026-09-03):
//   - TStorePbBlobT: the GetPgBf per-record memo is invalidated by the
//     variable-length setters (SetFieldStr/StrV/IntV/...) whose Put relocates
//     the record, and per record inside the delete loops. Before, the memo kept
//     the pre-relocation pointer and the next read of that record hit a freed
//     (reusable) slot.
//   - TStoreImpl: AddRec / UpdateRec / the field setters mark the metadata dirty,
//     so the .GenericStore file (which also carries the serializators' string
//     codebooks) is rewritten on close for stores without a primary field.
//   - TPbBlobRecMapDense::TrimLeadingEmpty shifts in place (no second copy of a
//     >1 GB map) and, for large maps, only trims with hysteresis. Small maps keep
//     trimming immediately, so the "offset == first live id" semantics the
//     existing tests pin are unchanged.

#include <qminer.h>
#include <qminer_storage.h>
#include "gtest/gtest.h"

using namespace TQm;

namespace {

void FreshDir(const TStr& FPath)
{
    if (TDir::Exists(FPath)) { TDir::DelNonEmptyDir(FPath); }
    TDir::GenDir(FPath);
}

void EnsureQmEnv()
{
    if (!TQm::TEnv::IsInit()) { TQm::TEnv::Init(); }
    if (!TUnicodeDef::IsDef()) { TUnicodeDef::Load("./src/glib/bin/UnicodeDef.Bin"); }
}

// a long, non-repetitive string (Len chars)
TStr MakeLongStr(const int& Len, const int& Seed)
{
    TChA ChA;
    for (int ChN = 0; ChN < Len; ChN++) { ChA += char('a' + (ChN * 7 + Seed) % 26); }
    return TStr(ChA);
}

TPgBlobPt MakePt(const int64& N)
{
    return TPgBlobPt(int16(0), uint32(N), uint16(N % 1000));
}

} // namespace

// a relocating setter (the new value no longer fits in the record's slot) must
// not leave the GetPgBf memo pointing at the old slot: reads of the same record
// right after the setter, of both the changed and an unchanged field, and of a
// neighbour, must return the exact values - also after a close/reopen
TEST(StorageFixesTests, MemoStaleAfterSetFieldStr)
{
    const TStr FPath = "./storage_fixes_memo/";
    FreshDir(FPath);
    EnsureQmEnv();
    const TStr SchemaStr =
        "[{ \"name\": \"MemoStore\","
        "   \"options\": { \"type\": \"paged\" },"
        "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true },"
        "                 { \"name\": \"Text\", \"type\": \"string\" },"
        "                 { \"name\": \"Tags\", \"type\": \"string_v\" },"
        "                 { \"name\": \"Nums\", \"type\": \"int_v\" } ]"
        "}]";
    const int Recs = 50;
    const TStr LongStr = MakeLongStr(3000, 1);
    const TStr LongStr2 = MakeLongStr(4000, 2);
    // expected values per record, kept in sync with every setter call below
    TVec<TStr> TextV; TVec<TStrV> TagsV; TVec<TIntV> NumsV;
    for (int RecN = 0; RecN < Recs; RecN++) {
        TextV.Add(TStr::Fmt("text%d", RecN));
        TStrV Tags; Tags.Add(TStr::Fmt("tag%d", RecN)); TagsV.Add(Tags);
        TIntV Nums; Nums.Add(RecN); NumsV.Add(Nums);
    }
    TUInt64V RecIdV;
    {
        PBase Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(SchemaStr), 10000000, 10000000, true);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("MemoStore");
        const int NameId = Store->GetFieldId("Name");
        const int TextId = Store->GetFieldId("Text");
        const int TagsId = Store->GetFieldId("Tags");
        const int NumsId = Store->GetFieldId("Nums");
        for (int RecN = 0; RecN < Recs; RecN++) {
            RecIdV.Add(Store->AddRec(TJsonVal::GetValFromStr(TStr::Fmt(
                "{ \"Name\": \"rec%d\", \"Text\": \"text%d\", \"Tags\": [\"tag%d\"], \"Nums\": [%d] }",
                RecN, RecN, RecN, RecN))));
        }
        ASSERT_EQ(Recs, (int)Store->GetRecs());

        // SetFieldStr: prime the memo with the record, then grow it far past its slot
        const uint64 Rec10 = RecIdV[10]; const uint64 Rec11 = RecIdV[11];
        EXPECT_EQ(TStr("text10"), Store->GetFieldStr(Rec10, TextId));
        Store->SetFieldStr(Rec10, TextId, LongStr); TextV[10] = LongStr;
        EXPECT_EQ(LongStr, Store->GetFieldStr(Rec10, TextId));
        EXPECT_EQ(TStr("rec10"), Store->GetFieldStr(Rec10, NameId));
        EXPECT_EQ(TStr("text11"), Store->GetFieldStr(Rec11, TextId));
        EXPECT_EQ(TStr("rec11"), Store->GetFieldStr(Rec11, NameId));
        // shrink it again and grow the neighbour: the freed large slot is a
        // candidate for reuse, so a stale memo would now read the wrong record
        Store->SetFieldStr(Rec10, TextId, "short"); TextV[10] = "short";
        Store->SetFieldStr(Rec11, TextId, LongStr2); TextV[11] = LongStr2;
        EXPECT_EQ(TStr("short"), Store->GetFieldStr(Rec10, TextId));
        EXPECT_EQ(LongStr2, Store->GetFieldStr(Rec11, TextId));
        EXPECT_EQ(TStr("rec10"), Store->GetFieldStr(Rec10, NameId));
        EXPECT_EQ(TStr("rec11"), Store->GetFieldStr(Rec11, NameId));

        // SetFieldStrV goes through the same GetRecData/Put path
        const uint64 Rec20 = RecIdV[20];
        TStrV NewTags; for (int TagN = 0; TagN < 300; TagN++) { NewTags.Add(TStr::Fmt("tag-%d-%d", 20, TagN)); }
        EXPECT_EQ(TStr("text20"), Store->GetFieldStr(Rec20, TextId));
        Store->SetFieldStrV(Rec20, TagsId, NewTags); TagsV[20] = NewTags;
        TStrV GotTags; Store->GetFieldStrV(Rec20, TagsId, GotTags);
        EXPECT_TRUE(NewTags == GotTags);
        EXPECT_EQ(TStr("text20"), Store->GetFieldStr(Rec20, TextId));
        EXPECT_EQ(TStr("rec20"), Store->GetFieldStr(Rec20, NameId));

        // SetFieldIntV as well
        const uint64 Rec30 = RecIdV[30];
        TIntV NewNums; for (int NumN = 0; NumN < 1000; NumN++) { NewNums.Add(NumN * 3); }
        EXPECT_EQ(TStr("text30"), Store->GetFieldStr(Rec30, TextId));
        Store->SetFieldIntV(Rec30, NumsId, NewNums); NumsV[30] = NewNums;
        TIntV GotNums; Store->GetFieldIntV(Rec30, NumsId, GotNums);
        EXPECT_TRUE(NewNums == GotNums);
        EXPECT_EQ(TStr("text30"), Store->GetFieldStr(Rec30, TextId));
        EXPECT_EQ(TStr("rec30"), Store->GetFieldStr(Rec30, NameId));

        // every record still reads back exactly
        for (int RecN = 0; RecN < Recs; RecN++) {
            const uint64 RecId = RecIdV[RecN];
            EXPECT_EQ(TStr::Fmt("rec%d", RecN), Store->GetFieldStr(RecId, NameId)) << RecN;
            EXPECT_EQ(TextV[RecN], Store->GetFieldStr(RecId, TextId)) << RecN;
            TStrV Tags; Store->GetFieldStrV(RecId, TagsId, Tags);
            EXPECT_TRUE(TagsV[RecN] == Tags) << RecN;
            TIntV Nums; Store->GetFieldIntV(RecId, NumsId, Nums);
            EXPECT_TRUE(NumsV[RecN] == Nums) << RecN;
        }
        TStorage::SaveBase(Base);
    }
    // the relocated records persist correctly
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("MemoStore");
        const int NameId = Store->GetFieldId("Name");
        const int TextId = Store->GetFieldId("Text");
        const int TagsId = Store->GetFieldId("Tags");
        const int NumsId = Store->GetFieldId("Nums");
        ASSERT_EQ(Recs, (int)Store->GetRecs());
        for (int RecN = 0; RecN < Recs; RecN++) {
            const uint64 RecId = RecIdV[RecN];
            ASSERT_TRUE(Store->IsRecId(RecId)) << RecN;
            EXPECT_EQ(TStr::Fmt("rec%d", RecN), Store->GetFieldStr(RecId, NameId)) << RecN;
            EXPECT_EQ(TextV[RecN], Store->GetFieldStr(RecId, TextId)) << RecN;
            TStrV Tags; Store->GetFieldStrV(RecId, TagsId, Tags);
            EXPECT_TRUE(TagsV[RecN] == Tags) << RecN;
            TIntV Nums; Store->GetFieldIntV(RecId, NumsId, Nums);
            EXPECT_TRUE(NumsV[RecN] == Nums) << RecN;
        }
    }
    TDir::DelNonEmptyDir(FPath);
}

namespace {

// ST1 (2026-11-12 review): an update whose JSON holds the primary field and grows the
// record past its slot moves the record. Before the fix, UpdateRec read the primary key
// back through the GetPgBf memo of the freed slot; the assert was swallowed by AddRec and
// the primary-map entry, already removed, was never added back, so the next AddRec with
// the same key created a duplicate record (in ER: a duplicate source after a restore).
// The texts stay inline: a value over 2048 bytes (MxToastLen, PG_PAGE_SIZE / 4) is TOAST-ed,
// which leaves only a pointer in the record, so the record would not grow and never move
void CheckUpdateThatMovesRecord(const TStr& FPath, const TStr& StoreLoc)
{
    FreshDir(FPath);
    EnsureQmEnv();
    const TStr SchemaStr = TStr::Fmt(
        "[{ \"name\": \"MoveStore\","
        "   \"options\": { \"type\": \"paged\" },"
        "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true, \"store\": \"%s\" },"
        "                 { \"name\": \"Text\", \"type\": \"string\", \"store\": \"%s\" } ]"
        "}]", StoreLoc.CStr(), StoreLoc.CStr());
    // ~500-byte records fill each 8 KB page to within a few hundred bytes, so growing one
    // of them to ~1800 bytes cannot stay on its page
    const int Recs = 50, ShortLen = 500, LongLen = 1800;
    TStrV NameV, TextV;
    for (int RecN = 0; RecN < Recs; RecN++) {
        NameV.Add(TStr::Fmt("rec%d", RecN));
        TextV.Add(MakeLongStr(ShortLen, RecN));
    }
    // pages of the section that holds the records (TPgBlob::Put moves a record that no
    // longer fits its page to a newly created page)
    const TStr SectionNm = (StoreLoc == "memory") ? "mem_storage" : "blob_storage";
    TUInt64V RecIdV;
    {
        PBase Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(SchemaStr), 10000000, 10000000, true);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("MoveStore");
        const int NameId = Store->GetFieldId("Name");
        const int TextId = Store->GetFieldId("Text");
        auto GetPages = [&]() { return Store->GetStats()->GetObjKey(SectionNm)->GetObjInt("loaded_pages"); };
        for (int RecN = 0; RecN < Recs; RecN++) {
            PJsonVal RecVal = TJsonVal::NewObj();
            RecVal->AddToObj("Name", NameV[RecN]);
            RecVal->AddToObj("Text", TextV[RecN]);
            RecIdV.Add(Store->AddRec(RecVal));
        }
        ASSERT_EQ(Recs, (int)Store->GetRecs());

        // AddRec of an existing key updates the record (the way ER restores a source):
        // prime the memo with the record, then grow it far past its slot
        const uint64 Rec10 = RecIdV[10];
        EXPECT_EQ(TextV[10], Store->GetFieldStr(Rec10, TextId));
        TextV[10] = MakeLongStr(LongLen, 3);
        PJsonVal UpdateVal = TJsonVal::NewObj();
        UpdateVal->AddToObj("Name", NameV[10]);
        UpdateVal->AddToObj("Text", TextV[10]);
        const int PagesBefore = GetPages();
        EXPECT_EQ(Rec10, Store->AddRec(UpdateVal));
        // the update must really have moved the record, or this test checks nothing
        EXPECT_GT(GetPages(), PagesBefore);
        // the record reads back right away and is still found by its key
        EXPECT_EQ(TextV[10], Store->GetFieldStr(Rec10, TextId));
        EXPECT_EQ(NameV[10], Store->GetFieldStr(Rec10, NameId));
        ASSERT_TRUE(Store->IsRecNm(NameV[10]));
        EXPECT_EQ(Rec10, Store->GetRecId(NameV[10]));

        // UpdateRec that grows the record and changes its key
        const uint64 Rec11 = RecIdV[11];
        EXPECT_EQ(TextV[11], Store->GetFieldStr(Rec11, TextId));
        NameV[11] = "rec11-renamed"; TextV[11] = MakeLongStr(LongLen, 4);
        UpdateVal = TJsonVal::NewObj();
        UpdateVal->AddToObj("Name", NameV[11]);
        UpdateVal->AddToObj("Text", TextV[11]);
        Store->UpdateRec(Rec11, UpdateVal);
        EXPECT_EQ(TextV[11], Store->GetFieldStr(Rec11, TextId));
        EXPECT_EQ(NameV[11], Store->GetFieldStr(Rec11, NameId));
        EXPECT_FALSE(Store->IsRecNm("rec11"));
        ASSERT_TRUE(Store->IsRecNm(NameV[11]));
        EXPECT_EQ(Rec11, Store->GetRecId(NameV[11]));

        // shrink the first record so its large slot can be reused, and grow a neighbour:
        // a stale memo would now read the wrong record
        const uint64 Rec12 = RecIdV[12];
        EXPECT_EQ(TextV[10], Store->GetFieldStr(Rec10, TextId));
        TextV[10] = "short";
        UpdateVal = TJsonVal::NewObj();
        UpdateVal->AddToObj("Name", NameV[10]);
        UpdateVal->AddToObj("Text", TextV[10]);
        EXPECT_EQ(Rec10, Store->AddRec(UpdateVal));
        TextV[12] = MakeLongStr(LongLen, 5);
        UpdateVal = TJsonVal::NewObj();
        UpdateVal->AddToObj("Name", NameV[12]);
        UpdateVal->AddToObj("Text", TextV[12]);
        EXPECT_EQ(Rec12, Store->AddRec(UpdateVal));
        EXPECT_EQ(TextV[10], Store->GetFieldStr(Rec10, TextId));
        EXPECT_EQ(TextV[12], Store->GetFieldStr(Rec12, TextId));

        // adding a key again finds its record instead of adding a duplicate
        PJsonVal KeyVal = TJsonVal::NewObj(); KeyVal->AddToObj("Name", NameV[10]);
        EXPECT_EQ(Rec10, Store->AddRec(KeyVal));
        EXPECT_EQ(Recs, (int)Store->GetRecs());
        for (int RecN = 0; RecN < Recs; RecN++) {
            const uint64 RecId = RecIdV[RecN];
            EXPECT_EQ(RecId, Store->GetRecId(NameV[RecN])) << RecN;
            EXPECT_EQ(NameV[RecN], Store->GetFieldStr(RecId, NameId)) << RecN;
            EXPECT_EQ(TextV[RecN], Store->GetFieldStr(RecId, TextId)) << RecN;
        }
        TStorage::SaveBase(Base);
    }
    // the primary map is saved with the moved records
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("MoveStore");
        const int NameId = Store->GetFieldId("Name");
        const int TextId = Store->GetFieldId("Text");
        ASSERT_EQ(Recs, (int)Store->GetRecs());
        for (int RecN = 0; RecN < Recs; RecN++) {
            const uint64 RecId = RecIdV[RecN];
            ASSERT_TRUE(Store->IsRecNm(NameV[RecN])) << RecN;
            EXPECT_EQ(RecId, Store->GetRecId(NameV[RecN])) << RecN;
            EXPECT_EQ(NameV[RecN], Store->GetFieldStr(RecId, NameId)) << RecN;
            EXPECT_EQ(TextV[RecN], Store->GetFieldStr(RecId, TextId)) << RecN;
        }
    }
    TDir::DelNonEmptyDir(FPath);
}

} // namespace

// ER keeps its primary keys in the memory section
TEST(StorageFixesTests, UpdateThatMovesRecordKeepsPrimaryKeyInMemory)
{
    CheckUpdateThatMovesRecord("./storage_fixes_move_mem/", "memory");
}

TEST(StorageFixesTests, UpdateThatMovesRecordKeepsPrimaryKeyOnDisk)
{
    CheckUpdateThatMovesRecord("./storage_fixes_move_disk/", "cache");
}

namespace {

// ST2 (2026-11-12 review): an update that fails half-way (a mistyped JSON value) must leave
// the record and its primary-map entry as they were, and AddRec must report the error.
// Before the fix UpdateRec removed the primary-map entry first and stored the disk section
// before serializing the memory section, and AddRec logged the error and returned
// TUInt64::Mx: the key was lost (the next AddRec with it created a duplicate) and the
// record kept half of the update. The in-place path (fixed-length fields only) wrote to
// the live page and could keep the fields before the failing one
void CheckFailedUpdateKeepsRecord(const TStr& FPath, const TStr& OptionsStr)
{
    FreshDir(FPath);
    EnsureQmEnv();
    const TStr SchemaStr = TStr::Fmt(
        "[{ \"name\": \"FailStore\",%s"
        "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true, \"store\": \"memory\" },"
        "                 { \"name\": \"Num1\", \"type\": \"int\", \"store\": \"memory\" },"
        "                 { \"name\": \"Num2\", \"type\": \"int\", \"store\": \"memory\" },"
        "                 { \"name\": \"Text\", \"type\": \"string\", \"store\": \"cache\" } ]"
        "}]", OptionsStr.CStr());
    const int Recs = 10;
    TUInt64V RecIdV;
    {
        PBase Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(SchemaStr), 10000000, 10000000, true);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("FailStore");
        const int Num1Id = Store->GetFieldId("Num1");
        const int Num2Id = Store->GetFieldId("Num2");
        const int TextId = Store->GetFieldId("Text");
        for (int RecN = 0; RecN < Recs; RecN++) {
            PJsonVal RecVal = TJsonVal::NewObj();
            RecVal->AddToObj("Name", TStr::Fmt("rec%d", RecN));
            RecVal->AddToObj("Num1", RecN);
            RecVal->AddToObj("Num2", RecN);
            RecVal->AddToObj("Text", TStr::Fmt("text%d", RecN));
            RecIdV.Add(Store->AddRec(RecVal));
        }
        ASSERT_EQ(Recs, (int)Store->GetRecs());

        // upsert of an existing key: the disk section (Text) is valid, the memory section
        // fails on Num1
        PJsonVal BadVal = TJsonVal::NewObj();
        BadVal->AddToObj("Name", "rec5");
        BadVal->AddToObj("Text", "changed5");
        BadVal->AddToObj("Num1", "not a number");
        EXPECT_ANY_THROW(Store->AddRec(BadVal));
        ASSERT_TRUE(Store->IsRecNm("rec5"));
        EXPECT_EQ((uint64)RecIdV[5], Store->GetRecId("rec5"));
        EXPECT_EQ(TStr("text5"), Store->GetFieldStr(RecIdV[5], TextId));
        EXPECT_EQ(5, Store->GetFieldInt(RecIdV[5], Num1Id));

        // fixed-length fields only (the in-place path of a paged store), failing on the second
        PJsonVal BadVal2 = TJsonVal::NewObj();
        BadVal2->AddToObj("Num1", 77);
        BadVal2->AddToObj("Num2", "not a number");
        EXPECT_ANY_THROW(Store->UpdateRec(RecIdV[6], BadVal2));
        EXPECT_EQ(6, Store->GetFieldInt(RecIdV[6], Num1Id));
        EXPECT_EQ(6, Store->GetFieldInt(RecIdV[6], Num2Id));

        // valid updates still go through, by key and in place
        PJsonVal GoodVal = TJsonVal::NewObj();
        GoodVal->AddToObj("Name", "rec7");
        GoodVal->AddToObj("Text", "changed7");
        GoodVal->AddToObj("Num1", 70);
        EXPECT_EQ((uint64)RecIdV[7], Store->AddRec(GoodVal));
        PJsonVal GoodVal2 = TJsonVal::NewObj();
        GoodVal2->AddToObj("Num2", 80);
        Store->UpdateRec(RecIdV[8], GoodVal2);
        EXPECT_EQ(TStr("changed7"), Store->GetFieldStr(RecIdV[7], TextId));
        EXPECT_EQ(70, Store->GetFieldInt(RecIdV[7], Num1Id));
        EXPECT_EQ(80, Store->GetFieldInt(RecIdV[8], Num2Id));

        // the key still finds its record instead of adding a duplicate
        PJsonVal KeyVal = TJsonVal::NewObj(); KeyVal->AddToObj("Name", "rec5");
        EXPECT_EQ((uint64)RecIdV[5], Store->AddRec(KeyVal));
        EXPECT_EQ(Recs, (int)Store->GetRecs());
        TStorage::SaveBase(Base);
    }
    // the primary map saved on close still has every key
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("FailStore");
        const int Num1Id = Store->GetFieldId("Num1");
        const int TextId = Store->GetFieldId("Text");
        ASSERT_EQ(Recs, (int)Store->GetRecs());
        for (int RecN = 0; RecN < Recs; RecN++) {
            ASSERT_TRUE(Store->IsRecNm(TStr::Fmt("rec%d", RecN))) << RecN;
            EXPECT_EQ((uint64)RecIdV[RecN], Store->GetRecId(TStr::Fmt("rec%d", RecN))) << RecN;
        }
        EXPECT_EQ(TStr("text5"), Store->GetFieldStr(RecIdV[5], TextId));
        EXPECT_EQ(5, Store->GetFieldInt(RecIdV[5], Num1Id));
        EXPECT_EQ(6, Store->GetFieldInt(RecIdV[6], Num1Id));
        EXPECT_EQ(TStr("changed7"), Store->GetFieldStr(RecIdV[7], TextId));
    }
    TDir::DelNonEmptyDir(FPath);
}

} // namespace

TEST(StorageFixesTests, FailedUpdateKeepsRecordAndKeyPaged)
{
    CheckFailedUpdateKeepsRecord("./storage_fixes_failupd_paged/", " \"options\": { \"type\": \"paged\" },");
}

TEST(StorageFixesTests, FailedUpdateKeepsRecordAndKeyGeneric)
{
    CheckFailedUpdateKeepsRecord("./storage_fixes_failupd_generic/", "");
}

// ST3 (2026-11-12 review): UpdateRec (and AddRec of an existing key) replacing a TOAST-ed value
// (over 2048 bytes) never freed the old value, so repeated upserts grew the page blob by
// the full value each time. Each replaced value is now freed once the new record is stored
TEST(StorageFixesTests, UpdateRecFreesReplacedToast)
{
    const TStr FPath = "./storage_fixes_toast/";
    FreshDir(FPath);
    EnsureQmEnv();
    const TStr SchemaStr =
        "[{ \"name\": \"ToastStore\","
        "   \"options\": { \"type\": \"paged\" },"
        "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true, \"store\": \"memory\" },"
        "                 { \"name\": \"Text\", \"type\": \"string\", \"store\": \"cache\" } ]"
        "}]";
    const int Updates = 100, TextLen = 3000;
    TStr Text0, Text1;
    uint64 Rec0, Rec1;
    {
        PBase Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(SchemaStr), 10000000, 10000000, true);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("ToastStore");
        const int TextId = Store->GetFieldId("Text");
        auto GetPages = [&]() { return Store->GetStats()->GetObjKey("blob_storage")->GetObjInt("loaded_pages"); };
        Text0 = MakeLongStr(TextLen, 0); Text1 = MakeLongStr(TextLen, 1);
        PJsonVal RecVal = TJsonVal::NewObj();
        RecVal->AddToObj("Name", "rec0"); RecVal->AddToObj("Text", Text0);
        Rec0 = Store->AddRec(RecVal);
        RecVal = TJsonVal::NewObj();
        RecVal->AddToObj("Name", "rec1"); RecVal->AddToObj("Text", Text1);
        Rec1 = Store->AddRec(RecVal);
        const int PagesBefore = GetPages();
        for (int UpdN = 1; UpdN <= Updates; UpdN++) {
            Text0 = MakeLongStr(TextLen, UpdN + 1);
            PJsonVal UpdVal = TJsonVal::NewObj();
            UpdVal->AddToObj("Name", "rec0"); UpdVal->AddToObj("Text", Text0);
            if (UpdN % 2 == 0) {
                EXPECT_EQ(Rec0, Store->AddRec(UpdVal));
            } else {
                Store->UpdateRec(Rec0, UpdVal);
            }
        }
        EXPECT_EQ(Text0, Store->GetFieldStr(Rec0, TextId));
        EXPECT_EQ(Text1, Store->GetFieldStr(Rec1, TextId));
        // two 3000-byte values fit a page: a leak would add a page every second update
        // (about 50 here), freeing keeps the blob at the two or three pages it needs
        EXPECT_LT(GetPages() - PagesBefore, 10);
        TStorage::SaveBase(Base);
    }
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("ToastStore");
        const int TextId = Store->GetFieldId("Text");
        EXPECT_EQ(Text0, Store->GetFieldStr(Rec0, TextId));
        EXPECT_EQ(Text1, Store->GetFieldStr(Rec1, TextId));
    }
    TDir::DelNonEmptyDir(FPath);
}

// ST5 (2026-11-12 review): a blob base whose main file lists a segment that is missing (or
// empty) must fail to open. faUpdate used to recreate the segment empty and hand out the
// addresses of its lost blobs again (old blob pointers then read other blobs); faRestore
// silently dropped the segment and every one after it
TEST(StorageFixesTests, BlobBaseMissingSegmentFailsToOpen)
{
    const TStr FPath = "./storage_fixes_blobbs/";
    FreshDir(FPath);
    EnsureQmEnv();
    const TStr BlobBsFNm = FPath + "segs";
    // same naming as TMBlobBs::GetSegFNm
    auto GetSegFNm = [&](const int& SegN) { return FPath + "segs.mbb" + TStr::GetNrNumFExt(SegN, 5); };
    // small segments, so the blobs spread over several of them
    const int MxSegLen = 5000, Blobs = 20;
    TStrV ValV; TVec<TBlobPt> BlobPtV;
    {
        PBlobBs BlobBs = TMBlobBs::New(BlobBsFNm, faCreate, MxSegLen);
        for (int BlobN = 0; BlobN < Blobs; BlobN++) {
            ValV.Add(MakeLongStr(600, BlobN));
            TMOut MOut; ValV.Last().Save(MOut);
            BlobPtV.Add(BlobBs->PutBlob(MOut.GetSIn()));
        }
    }
    ASSERT_TRUE(TFile::Exists(GetSegFNm(0)));
    ASSERT_TRUE(TFile::Exists(GetSegFNm(1)));
    ASSERT_TRUE(TFile::Exists(GetSegFNm(2)));
    auto CheckBlobs = [&](const PBlobBs& BlobBs) {
        for (int BlobN = 0; BlobN < Blobs; BlobN++) {
            PSIn SIn = BlobBs->GetBlob(BlobPtV[BlobN]);
            EXPECT_EQ(ValV[BlobN], TStr(*SIn)) << BlobN;
        }
    };
    // intact base
    { PBlobBs BlobBs = TMBlobBs::New(BlobBsFNm, faUpdate); CheckBlobs(BlobBs); }
    // missing segment in the middle
    const TStr Seg1FNm = GetSegFNm(1), Seg1BakFNm = FPath + "seg1.bak";
    TFile::Move(Seg1FNm, Seg1BakFNm);
    EXPECT_ANY_THROW(TMBlobBs::New(BlobBsFNm, faUpdate));
    EXPECT_FALSE(TFile::Exists(Seg1FNm));
    EXPECT_ANY_THROW(TMBlobBs::New(BlobBsFNm, faRestore));
    EXPECT_FALSE(TFile::Exists(Seg1FNm));
    // empty segment file
    { TFOut FOut(Seg1FNm); }
    EXPECT_ANY_THROW(TMBlobBs::New(BlobBsFNm, faUpdate));
    TFile::Del(Seg1FNm);
    // put back, the base opens and reads again (also in restore mode)
    TFile::Move(Seg1BakFNm, Seg1FNm);
    { PBlobBs BlobBs = TMBlobBs::New(BlobBsFNm, faUpdate); CheckBlobs(BlobBs); }
    { PBlobBs BlobBs = TMBlobBs::New(BlobBsFNm, faRestore); CheckBlobs(BlobBs); }
    TDir::DelNonEmptyDir(FPath);
}

namespace {

// stores for the join tests: QArt.hasStory is a field join without a frequency field whose
// inverse is a small index join (Article.hasStory / Story.hasArticle in ER), QArt.inEvent a
// field join with an int16 frequency field and a small inverse index join, QEvent.tags a
// small index join without an inverse
const char* JoinSchemaStr =
    "[{ \"name\": \"QArt\", \"options\": { \"type\": \"paged\" },"
    "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true } ],"
    "   \"joins\": [ { \"name\": \"hasStory\", \"type\": \"field\", \"store\": \"QStory\", \"inverse\": \"hasArticle\", \"storage\": \"uint-\" },"
    "                { \"name\": \"inEvent\", \"type\": \"field\", \"store\": \"QEvent\", \"inverse\": \"hasArticle\", \"storage\": \"small\" } ] },"
    " { \"name\": \"QStory\", \"options\": { \"type\": \"paged\" },"
    "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true } ],"
    "   \"joins\": [ { \"name\": \"hasArticle\", \"type\": \"index\", \"store\": \"QArt\", \"inverse\": \"hasStory\", \"storage\": \"small\" } ] },"
    " { \"name\": \"QEvent\", \"options\": { \"type\": \"paged\" },"
    "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true } ],"
    "   \"joins\": [ { \"name\": \"hasArticle\", \"type\": \"index\", \"store\": \"QArt\", \"inverse\": \"inEvent\", \"storage\": \"small\" },"
    "                { \"name\": \"tags\", \"type\": \"index\", \"store\": \"QArt\", \"storage\": \"small\" } ] }]";

uint64 AddNamedRec(const TWPt<TStore>& Store, const TStr& Name)
{
    PJsonVal RecVal = TJsonVal::NewObj(); RecVal->AddToObj("Name", Name);
    return Store->AddRec(RecVal);
}

// keeps the messages it is given, to check what TEnv::Error was told
class TCollectNotify : public TNotify {
public:
    TStrV MsgV;
    void OnStatus(const TStr& MsgStr) { MsgV.Add(MsgStr); }
};

} // namespace

// Q1 (2026-11-12 review): the gix sums join frequencies, so re-adding a field join to its
// current target indexed the inverse posting a second time; the later move deleted it with
// frequency 1 and left the record listed under its old target. Same for the mirrored case
// (an index join whose inverse is a field join) and for a changed frequency.
// Q3: HasJoin reported a join that was deleted but not yet merged out of its itemset.
// Q5: a small-gix frequency over 32767 wrapped to a negative delete marker
TEST(StorageFixesTests, JoinReAddMoveAndFrequency)
{
    const TStr FPath = "./storage_fixes_joins/";
    FreshDir(FPath);
    EnsureQmEnv();
    PBase Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(JoinSchemaStr), 10000000, 10000000, true);
    TWPt<TStore> ArtStore = Base->GetStoreByStoreNm("QArt");
    TWPt<TStore> StoryStore = Base->GetStoreByStoreNm("QStory");
    TWPt<TStore> EventStore = Base->GetStoreByStoreNm("QEvent");
    const uint64 A0 = AddNamedRec(ArtStore, "a0"), A1 = AddNamedRec(ArtStore, "a1");
    const uint64 S0 = AddNamedRec(StoryStore, "s0"), S1 = AddNamedRec(StoryStore, "s1");
    const uint64 E0 = AddNamedRec(EventStore, "e0"), E1 = AddNamedRec(EventStore, "e1");
    const int HasStoryFieldId = ArtStore->GetFieldId("hasStoryId");
    const int InEventFieldId = ArtStore->GetFieldId("inEventId");
    const int InEventFqFieldId = ArtStore->GetFieldId("inEventFq");
    // the single record a join leads to and its frequency, (TUInt64::Mx, 0) when it leads nowhere
    auto GetJoin = [&](const TWPt<TStore>& Store, const uint64& RecId, const TStr& JoinNm) {
        PRecSet RecSet = Store->GetRec(RecId).DoJoin(Base, JoinNm);
        EXPECT_LE(RecSet->GetRecs(), 1) << JoinNm.CStr();
        return RecSet->Empty() ? TUInt64IntPr(TUInt64::Mx, 0) : TUInt64IntPr(RecSet->GetRecId(0), RecSet->GetRecFq(0));
    };

    // field join re-added to its current target: one posting of frequency 1
    ArtStore->AddJoin("hasStory", A0, S0);
    ArtStore->AddJoin("hasStory", A0, S0);
    EXPECT_EQ(TUInt64IntPr(A0, 1), GetJoin(StoryStore, S0, "hasArticle"));
    // moved to another story: gone from the old one. HasJoin first, before a DoJoin merges
    // the old story's itemset
    ArtStore->AddJoin("hasStory", A0, S1);
    EXPECT_FALSE(StoryStore->HasJoin("hasArticle", S0));
    EXPECT_TRUE(StoryStore->HasJoin("hasArticle", S1));
    EXPECT_EQ(TUInt64IntPr(TUInt64::Mx, 0), GetJoin(StoryStore, S0, "hasArticle"));
    EXPECT_EQ(TUInt64IntPr(A0, 1), GetJoin(StoryStore, S1, "hasArticle"));
    EXPECT_EQ(S1, ArtStore->GetFieldUInt64Safe(A0, HasStoryFieldId));

    // mirrored: the index join re-added from the story side, then moved back
    StoryStore->AddJoin("hasArticle", S1, A0);
    EXPECT_EQ(TUInt64IntPr(A0, 1), GetJoin(StoryStore, S1, "hasArticle"));
    StoryStore->AddJoin("hasArticle", S0, A0);
    EXPECT_FALSE(StoryStore->HasJoin("hasArticle", S1));
    EXPECT_EQ(TUInt64IntPr(TUInt64::Mx, 0), GetJoin(StoryStore, S1, "hasArticle"));
    EXPECT_EQ(TUInt64IntPr(A0, 1), GetJoin(StoryStore, S0, "hasArticle"));
    EXPECT_EQ(S0, ArtStore->GetFieldUInt64Safe(A0, HasStoryFieldId));

    // field join with a frequency field: re-adding keeps the frequency, a new one replaces it
    ArtStore->AddJoin("inEvent", A1, E0, 5);
    ArtStore->AddJoin("inEvent", A1, E0, 5);
    EXPECT_EQ(TUInt64IntPr(A1, 5), GetJoin(EventStore, E0, "hasArticle"));
    ArtStore->AddJoin("inEvent", A1, E0, 7);
    EXPECT_EQ(TUInt64IntPr(A1, 7), GetJoin(EventStore, E0, "hasArticle"));
    EXPECT_EQ(7, ArtStore->GetFieldInt64Safe(A1, InEventFqFieldId));
    ArtStore->AddJoin("inEvent", A1, E1, 3);
    EXPECT_EQ(TUInt64IntPr(TUInt64::Mx, 0), GetJoin(EventStore, E0, "hasArticle"));
    EXPECT_EQ(TUInt64IntPr(A1, 3), GetJoin(EventStore, E1, "hasArticle"));
    // mirrored with a frequency: same frequency is a no-op, a new one replaces it
    EventStore->AddJoin("hasArticle", E1, A1, 3);
    EXPECT_EQ(TUInt64IntPr(A1, 3), GetJoin(EventStore, E1, "hasArticle"));
    EventStore->AddJoin("hasArticle", E1, A1, 9);
    EXPECT_EQ(TUInt64IntPr(A1, 9), GetJoin(EventStore, E1, "hasArticle"));
    EXPECT_EQ(E1, ArtStore->GetFieldUInt64Safe(A1, InEventFieldId));
    EXPECT_EQ(9, ArtStore->GetFieldInt64Safe(A1, InEventFqFieldId));

    // Q5: a frequency over the int16 range is clamped, and deleting it with the same
    // frequency removes it. Each such add or partial delete is reported with its key
    // and both record ids, and so is an add with a negative frequency (2026-12-07): the
    // gix only says "negative item count <RecId>:<Fq>" when it drops the item later
    TCollectNotify* ErrNotify = new TCollectNotify;
    const PNotify OldErrNotify = TQm::TEnv::Error;
    TQm::TEnv::Error = ErrNotify;
    EventStore->AddJoin("tags", E0, A0, 100); // an ordinary frequency is not reported
    EventStore->DelJoin("tags", E0, A0, 100);
    EventStore->DelJoin("tags", E0, A0);      // nor is the delete of the whole join
    EXPECT_EQ(0, ErrNotify->MsgV.Len());
    EventStore->AddJoin("tags", E0, A0, 40000);
    EXPECT_EQ(TUInt64IntPr(A0, (int)TSInt::Mx), GetJoin(EventStore, E0, "tags"));
    EventStore->DelJoin("tags", E0, A0, 40000);
    EXPECT_EQ(TUInt64IntPr(TUInt64::Mx, 0), GetJoin(EventStore, E0, "tags"));
    EventStore->AddJoin("tags", E1, A1, TInt::Mn);
    const TStrV ErrMsgV = ErrNotify->MsgV;
    TQm::TEnv::Error = OldErrNotify;
    // the gix may already have dropped the negative item and said so, without the key
    ASSERT_LE(3, ErrMsgV.Len()) << TStr::GetStr(ErrMsgV, " | ").CStr();
    for (int MsgN = 3; MsgN < ErrMsgV.Len(); MsgN++) {
        EXPECT_STREQ(("Warning: negative item count " + TUInt64::GetStr(A1) + ":-32767!").CStr(), ErrMsgV[MsgN].CStr());
    }
    const TStr E0A0Str = "key 'Jointags' of store " + TUInt::GetStr(EventStore->GetStoreId()) +
        ", word " + TUInt64::GetStr(E0) + ", record " + TUInt64::GetStr(A0);
    EXPECT_STREQ(("Warning: small index add with frequency 40000 (stored as 32767): " + E0A0Str).CStr(), ErrMsgV[0].CStr());
    EXPECT_STREQ(("Warning: small index partial delete with frequency 40000 (stored as -32767): " + E0A0Str).CStr(), ErrMsgV[1].CStr());
    EXPECT_TRUE(ErrMsgV[2].StartsWith("Warning: small index add with frequency -2147483648 (stored as -32767): key 'Jointags'")) << ErrMsgV[2].CStr();

    // the state survives a save and reload
    TStorage::SaveBase(Base);
    Base.Clr();
    Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
    StoryStore = Base->GetStoreByStoreNm("QStory");
    EventStore = Base->GetStoreByStoreNm("QEvent");
    EXPECT_EQ(TUInt64IntPr(A0, 1), GetJoin(StoryStore, S0, "hasArticle"));
    EXPECT_EQ(TUInt64IntPr(TUInt64::Mx, 0), GetJoin(StoryStore, S1, "hasArticle"));
    EXPECT_EQ(TUInt64IntPr(TUInt64::Mx, 0), GetJoin(EventStore, E0, "hasArticle"));
    EXPECT_EQ(TUInt64IntPr(A1, 9), GetJoin(EventStore, E1, "hasArticle"));
    // the add with the negative frequency left nothing behind
    EXPECT_EQ(TUInt64IntPr(TUInt64::Mx, 0), GetJoin(EventStore, E1, "tags"));
    Base.Clr();
    TDir::DelNonEmptyDir(FPath);
}

namespace {

const char* QuerySchemaStr =
    "[{ \"name\": \"QDoc\", \"options\": { \"type\": \"paged\" },"
    "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true },"
    "                 { \"name\": \"Kind\", \"type\": \"string\" },"
    "                 { \"name\": \"Body\", \"type\": \"string\" } ],"
    "   \"keys\": [ { \"field\": \"Kind\", \"type\": \"value\" },"
    "               { \"field\": \"Body\", \"type\": \"text_position\" } ] }]";

PBase NewQueryBase(const TStr& FPath)
{
    FreshDir(FPath);
    EnsureQmEnv();
    PBase Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(QuerySchemaStr), 10000000, 10000000, true);
    TWPt<TStore> Store = Base->GetStoreByStoreNm("QDoc");
    PJsonVal RecVal = TJsonVal::NewObj();
    RecVal->AddToObj("Name", "d0");
    RecVal->AddToObj("Kind", "k");
    RecVal->AddToObj("Body", "alpha beta alpha beta alpha beta alpha beta");
    Store->AddRec(RecVal);
    return Base;
}

} // namespace

// Q4 (2026-11-12 review): an empty $or (top level or on a key) built an OR node without
// children, which _Search dereferenced as a null record set. It now matches nothing
TEST(StorageFixesTests, EmptyOrQueryMatchesNothing)
{
    const TStr FPath = "./storage_fixes_emptyor/";
    PBase Base = NewQueryBase(FPath);
    EXPECT_EQ(1, (int)Base->Search("{ \"$from\": \"QDoc\", \"Kind\": \"k\" }")->GetRecs());
    EXPECT_EQ(0, (int)Base->Search("{ \"$from\": \"QDoc\", \"$or\": [] }")->GetRecs());
    EXPECT_EQ(0, (int)Base->Search("{ \"$from\": \"QDoc\", \"Kind\": { \"$or\": [] } }")->GetRecs());
    EXPECT_EQ(0, (int)Base->Search("{ \"$from\": \"QDoc\", \"Kind\": \"k\", \"$or\": [] }")->GetRecs());
    // an empty list of conditions for a key is an error, not all records of the store
    EXPECT_ANY_THROW(Base->Search("{ \"$from\": \"QDoc\", \"Kind\": [] }"));
    Base.Clr();
    TDir::DelNonEmptyDir(FPath);
}

// Q6 (2026-11-12 review): with a NEAR distance a position of the last word was counted
// once for every item of the previous word near it. "alpha beta" x4: alpha is stored as
// items {0,2,4} and {6}, beta as {1,3,5} and {7}; within 2 positions beta at 5 is near both
// alpha items and was counted twice (frequency 5 instead of 4).
// Q9: the positional query constructor validated its (still empty) member instead of the
// word ids it was given
TEST(StorageFixesTests, PositionalQueryFrequencyAndWordIds)
{
    const TStr FPath = "./storage_fixes_pos/";
    PBase Base = NewQueryBase(FPath);
    TWPt<TStore> Store = Base->GetStoreByStoreNm("QDoc");
    const int KeyId = Base->GetIndexVoc()->GetKeyId(Store->GetStoreId(), "Body");
    TUInt64V WordIdV; Base->GetIndexVoc()->GetWordIdV(KeyId, "alpha beta", WordIdV);
    ASSERT_EQ(2, WordIdV.Len());
    ASSERT_TRUE(Base->GetIndexVoc()->IsWordId(KeyId, WordIdV[0]));
    ASSERT_TRUE(Base->GetIndexVoc()->IsWordId(KeyId, WordIdV[1]));
    // phrase: each beta follows an alpha
    TIntV PhraseDiffV; PhraseDiffV.Add(1);
    PRecSet RecSet = Base->GetIndex()->SearchTextPos(Base, KeyId, WordIdV, PhraseDiffV);
    ASSERT_EQ(1, (int)RecSet->GetRecs());
    EXPECT_EQ(4, RecSet->GetRecFq(0));
    // NEAR within 2 positions on either side: still the 4 positions of beta
    TIntV NearDiffV; NearDiffV.Add(-2);
    RecSet = Base->GetIndex()->SearchTextPos(Base, KeyId, WordIdV, NearDiffV);
    ASSERT_EQ(1, (int)RecSet->GetRecs());
    EXPECT_EQ(4, RecSet->GetRecFq(0));

    // Q9: unknown word ids are rejected, known ones accepted
    TUInt64V BadWordIdV; BadWordIdV.Add(WordIdV[0]); BadWordIdV.Add(1000000);
    EXPECT_ANY_THROW({ TQueryItem Item(Base, "QDoc", "Body", BadWordIdV, PhraseDiffV); });
    EXPECT_NO_THROW({ TQueryItem Item(Base, "QDoc", "Body", WordIdV, PhraseDiffV); });
    Base.Clr();
    TDir::DelNonEmptyDir(FPath);
}

// a non-paged store without a primary field: adding records (and later only
// updating codebook values) grows the string codebook, which is saved in
// .GenericStore - the file must be rewritten on close or the codebook ids
// written into the records have no strings after a reload
TEST(StorageFixesTests, CodebookSurvivesReloadWithoutPrimary)
{
    const TStr FPath = "./storage_fixes_codebook/";
    FreshDir(FPath);
    EnsureQmEnv();
    const TStr SchemaStr =
        "[{ \"name\": \"KindStore\","
        "   \"fields\": [ { \"name\": \"Kind\", \"type\": \"string\", \"codebook\": true },"
        "                 { \"name\": \"Num\", \"type\": \"int\" } ]"
        "}]";
    TStrV KindV; KindV.Add("alpha"); KindV.Add("beta"); KindV.Add("gamma");
    TUInt64V RecIdV;
    {
        PBase Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(SchemaStr), 10000000, 10000000, true);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("KindStore");
        ASSERT_FALSE(Store->HasRecNm());	// no primary field
        for (int RecN = 0; RecN < KindV.Len(); RecN++) {
            PJsonVal RecVal = TJsonVal::NewObj();
            RecVal->AddToObj("Kind", KindV[RecN]);
            RecVal->AddToObj("Num", RecN);
            RecIdV.Add(Store->AddRec(RecVal));
        }
        TStorage::SaveBase(Base);
    }
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("KindStore");
        const int KindId = Store->GetFieldId("Kind");
        const int NumId = Store->GetFieldId("Num");
        ASSERT_EQ(KindV.Len(), (int)Store->GetRecs());
        for (int RecN = 0; RecN < KindV.Len(); RecN++) {
            EXPECT_EQ(KindV[RecN], Store->GetFieldStr(RecIdV[RecN], KindId)) << RecN;
            EXPECT_EQ(RecN, Store->GetFieldInt(RecIdV[RecN], NumId)) << RecN;
        }
    }
    // a session that only sets a new codebook value (no add) must persist it too
    {
        PBase Base = TStorage::LoadBase(FPath, faUpdate, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("KindStore");
        const int KindId = Store->GetFieldId("Kind");
        Store->SetFieldStr(RecIdV[1], KindId, "delta"); KindV[1] = "delta";
        EXPECT_EQ(TStr("delta"), Store->GetFieldStr(RecIdV[1], KindId));
        TStorage::SaveBase(Base);
    }
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("KindStore");
        const int KindId = Store->GetFieldId("Kind");
        for (int RecN = 0; RecN < KindV.Len(); RecN++) {
            EXPECT_EQ(KindV[RecN], Store->GetFieldStr(RecIdV[RecN], KindId)) << RecN;
        }
    }
    TDir::DelNonEmptyDir(FPath);
}

// TPbBlobRecMapDense::TrimLeadingEmpty: small maps trim immediately (offset =
// first live id, as the existing tests pin); a map above the hysteresis
// threshold defers the trim until enough leading slots are empty, and then
// compacts them all at once - every live id stays addressable throughout
TEST(StorageFixesTests, DenseTrimHysteresis)
{
    // small map: immediate trim, offset advances to the first live id
    {
        TStorage::TPbBlobRecMapDense Map;
        for (int64 N = 0; N < 10; N++) { Map.AddDat((uint64)N, MakePt(N)); }
        Map.DelKey(0); Map.DelKey(1); Map.DelKey(2);
        EXPECT_EQ(int64(3), Map.TrimLeadingEmpty());
        EXPECT_EQ(uint64(3), Map.GetRecIdOffset());
        EXPECT_EQ(int64(7), Map.Slots());
        EXPECT_EQ(int64(7), Map.Len());
        EXPECT_FALSE(Map.IsKey(2));
        for (int64 N = 3; N < 10; N++) {
            ASSERT_TRUE(Map.IsKey((uint64)N)) << N;
            EXPECT_TRUE(Map.GetDat((uint64)N) == MakePt(N)) << N;
        }
        EXPECT_EQ(int64(0), Map.TrimLeadingEmpty());
        // adding after the trim keeps the offset
        Map.AddDat(10, MakePt(10));
        EXPECT_EQ(uint64(3), Map.GetRecIdOffset());
        EXPECT_TRUE(Map.GetDat(10) == MakePt(10));
    }
    // large map (> 1<<20 slots): a few leading deletes do not trim yet
    {
        const int64 Live = 100;
        const int64 FarId = (int64(1) << 20) + 50;
        TStorage::TPbBlobRecMapDense Map;
        for (int64 N = 0; N < Live; N++) { Map.AddDat((uint64)N, MakePt(N)); }
        Map.AddDat((uint64)FarId, MakePt(FarId));	// gap-fills up to FarId
        ASSERT_EQ(FarId + 1, Map.Slots());
        ASSERT_EQ(Live + 1, Map.Len());
        for (int64 N = 0; N < 10; N++) { Map.DelKey((uint64)N); }
        EXPECT_EQ(int64(0), Map.TrimLeadingEmpty());	// deferred: 10 < Slots/16
        EXPECT_EQ(uint64(0), Map.GetRecIdOffset());
        EXPECT_EQ(FarId + 1, Map.Slots());
        EXPECT_EQ(uint64(10), Map.GetFirstRecId());
        for (int64 N = 10; N < Live; N++) {
            ASSERT_TRUE(Map.IsKey((uint64)N)) << N;
            EXPECT_TRUE(Map.GetDat((uint64)N) == MakePt(N)) << N;
        }
        EXPECT_TRUE(Map.GetDat((uint64)FarId) == MakePt(FarId));
        // once the leading empty run is >= Slots/16, everything is trimmed in one go
        for (int64 N = 10; N < Live; N++) { Map.DelKey((uint64)N); }
        EXPECT_EQ(FarId, Map.TrimLeadingEmpty());
        EXPECT_EQ((uint64)FarId, Map.GetRecIdOffset());
        EXPECT_EQ(int64(1), Map.Slots());
        EXPECT_EQ(int64(1), Map.Len());
        EXPECT_FALSE(Map.IsKey((uint64)(Live - 1)));
        ASSERT_TRUE(Map.IsKey((uint64)FarId));
        EXPECT_TRUE(Map.GetDat((uint64)FarId) == MakePt(FarId));
        EXPECT_EQ((uint64)FarId, Map.GetFirstRecId());
        EXPECT_EQ((uint64)FarId, Map.GetLastRecId());
        TUInt64V KeyV; Map.GetKeyV(KeyV);
        ASSERT_EQ(1, KeyV.Len());
        EXPECT_EQ((uint64)FarId, (uint64)KeyV[0]);
        // ids keep growing after the trim
        Map.AddDat((uint64)FarId + 1, MakePt(FarId + 1));
        EXPECT_EQ(int64(2), Map.Slots());
        EXPECT_TRUE(Map.GetDat((uint64)FarId + 1) == MakePt(FarId + 1));
    }
}

// dense-map paged store: deleting the leading records trims the map in place;
// every remaining record stays readable by its (unchanged) id, the record set
// is right, and the ids survive a close/reopen
TEST(StorageFixesTests, DenseTrimNoReallocKeepsSemantics)
{
    const TStr FPath = "./storage_fixes_dense/";
    FreshDir(FPath);
    EnsureQmEnv();
    const TStr SchemaStr =
        "[{ \"name\": \"DenseStore\","
        "   \"options\": { \"type\": \"paged\", \"recIdMap\": \"dense\" },"
        "   \"fields\": [ { \"name\": \"Name\", \"type\": \"string\", \"primary\": true },"
        "                 { \"name\": \"Num\", \"type\": \"int\" } ]"
        "}]";
    const int Recs = 40;
    TUInt64V RecIdV;
    // checks that records [FirstLive, Recs) are exactly the live set
    auto CheckLive = [&](const TWPt<TStore>& Store, const int& FirstLive) {
        const int NameId = Store->GetFieldId("Name");
        const int NumId = Store->GetFieldId("Num");
        ASSERT_EQ(Recs - FirstLive, (int)Store->GetRecs());
        EXPECT_EQ((uint64)RecIdV[FirstLive], Store->GetFirstRecId());
        for (int RecN = 0; RecN < FirstLive; RecN++) { EXPECT_FALSE(Store->IsRecId(RecIdV[RecN])) << RecN; }
        for (int RecN = FirstLive; RecN < Recs; RecN++) {
            const uint64 RecId = RecIdV[RecN];
            ASSERT_TRUE(Store->IsRecId(RecId)) << RecN;
            EXPECT_EQ(TStr::Fmt("rec%d", RecN), Store->GetFieldStr(RecId, NameId)) << RecN;
            EXPECT_EQ(RecN, Store->GetFieldInt(RecId, NumId)) << RecN;
            EXPECT_EQ(RecId, Store->GetRecId(TStr::Fmt("rec%d", RecN))) << RecN;
        }
        TUInt64V AllRecIdV; Store->GetAllRecs()->GetRecIdV(AllRecIdV);
        ASSERT_EQ(Recs - FirstLive, AllRecIdV.Len());
        for (int RecN = FirstLive; RecN < Recs; RecN++) {
            EXPECT_EQ((uint64)RecIdV[RecN], (uint64)AllRecIdV[RecN - FirstLive]) << RecN;
        }
    };
    {
        PBase Base = TStorage::NewBase(FPath, TJsonVal::GetValFromStr(SchemaStr), 10000000, 10000000, true);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("DenseStore");
        EXPECT_EQ(TStr("TStorePbBlobDense"), Store->GetStoreType());
        for (int RecN = 0; RecN < Recs; RecN++) {
            RecIdV.Add(Store->AddRec(TJsonVal::GetValFromStr(TStr::Fmt("{ \"Name\": \"rec%d\", \"Num\": %d }", RecN, RecN))));
        }
        CheckLive(Store, 0);
        // rolling delete of the oldest records, twice (the second one trims an
        // already-trimmed map)
        TUInt64V DelRecIdV;
        for (int RecN = 0; RecN < 5; RecN++) { DelRecIdV.Add(RecIdV[RecN]); }
        Store->DeleteRecs(DelRecIdV);
        CheckLive(Store, 5);
        DelRecIdV.Clr();
        for (int RecN = 5; RecN < 8; RecN++) { DelRecIdV.Add(RecIdV[RecN]); }
        Store->DeleteRecs(DelRecIdV);
        CheckLive(Store, 8);
        TStorage::SaveBase(Base);
    }
    // the trimmed map (and its id offset) persists: same ids after a reload
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("DenseStore");
        EXPECT_EQ(TStr("TStorePbBlobDense"), Store->GetStoreType());
        CheckLive(Store, 8);
    }
    // the store stays writable and the id counter continues after the trim
    {
        PBase Base = TStorage::LoadBase(FPath, faUpdate, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("DenseStore");
        const uint64 NewRecId = Store->AddRec(TJsonVal::GetValFromStr(
            TStr::Fmt("{ \"Name\": \"rec%d\", \"Num\": %d }", Recs, Recs)));
        EXPECT_EQ((uint64)RecIdV.Last() + 1, NewRecId);
        RecIdV.Add(NewRecId);
        EXPECT_EQ(Recs - 8 + 1, (int)Store->GetRecs());
        TStorage::SaveBase(Base);
    }
    {
        PBase Base = TStorage::LoadBase(FPath, faRdOnly, 10000000, 10000000);
        TWPt<TStore> Store = Base->GetStoreByStoreNm("DenseStore");
        ASSERT_EQ(Recs - 8 + 1, (int)Store->GetRecs());
        EXPECT_TRUE(Store->IsRecId(RecIdV.Last()));
        EXPECT_EQ(TStr::Fmt("rec%d", Recs), Store->GetFieldStr(RecIdV.Last(), Store->GetFieldId("Name")));
        EXPECT_EQ((uint64)RecIdV[8], Store->GetFirstRecId());
    }
    TDir::DelNonEmptyDir(FPath);
}

///////////////////////////////////////////////////////////////////////////////
// TInMemStorage opened with lazy loading (fix of 2026-11-25). The values are
// read from disk a whole block at a time, on the first read of one of them, and
// a block is written back whole. A write into a block that was never read
// (SetVal, or AddVal into the partly filled last block) used to save the other
// values of that block empty, and after such an AddVal a read of the block ran
// past the end of its stored blob. Both now load the block first.

namespace {

const int InMemBlockSize = 5;

TStr GetInMemVal(const int& ValN) { return TStr::Fmt("value-%d", ValN); }

TStrV GetInMemValV(const int& Vals)
{
    TStrV ValV;
    for (int ValN = 0; ValN < Vals; ValN++) { ValV.Add(GetInMemVal(ValN)); }
    return ValV;
}

// creates a storage with the values "value-0", "value-1", ... and closes it
void CreateInMemStorage(const TStr& FPath, const int& Vals)
{
    FreshDir(FPath);
    PBlobBs BlobBs = TMBlobBs::New(FPath + "blobs", faCreate);
    TStorage::TInMemStorage Storage(FPath + "storage", BlobBs, InMemBlockSize);
    for (int ValN = 0; ValN < Vals; ValN++) {
        EXPECT_EQ((uint64)ValN, Storage.AddVal(TMem(GetInMemVal(ValN))));
    }
}

TStr GetInMemStorageVal(const TStorage::TInMemStorage& Storage, const uint64& ValId)
{
    TMem Mem; Storage.GetVal(ValId, Mem);
    return Mem.GetAsStr();
}

// reopens the storage with everything loaded and compares what was saved with
// ExpectedV (ExpectedV[0] is the value with the id FirstValId)
void CheckInMemStorage(const TStr& FPath, const TStrV& ExpectedV, const uint64& FirstValId = 0)
{
    PBlobBs BlobBs = TMBlobBs::New(FPath + "blobs", faRdOnly);
    TStorage::TInMemStorage Storage(FPath + "storage", BlobBs, faRdOnly);
    ASSERT_EQ((uint64)ExpectedV.Len(), Storage.Len());
    ASSERT_EQ(FirstValId, Storage.GetFirstValId());
    for (int ValN = 0; ValN < ExpectedV.Len(); ValN++) {
        EXPECT_STREQ(ExpectedV[ValN].CStr(), GetInMemStorageVal(Storage, FirstValId + ValN).CStr()) << "value id " << (FirstValId + ValN);
    }
}

} // namespace

// SetVal as the first access to a block: the other values of the block must be
// saved as they were
TEST(StorageFixesTests, InMemStorageLazySetValKeepsRestOfBlock)
{
    const TStr FPath = "./storage_fixes_inmem_setval/";
    const int Vals = 12; // the blocks hold the values 0-4, 5-9 and 10-11
    CreateInMemStorage(FPath, Vals);
    TStrV ExpectedV = GetInMemValV(Vals);
    {
        PBlobBs BlobBs = TMBlobBs::New(FPath + "blobs", faUpdate);
        TStorage::TInMemStorage Storage(FPath + "storage", BlobBs, faUpdate, true);
        // the middle block is only written, never read
        Storage.SetVal(7, TMem(TStr("changed-7"))); ExpectedV[7] = "changed-7";
        // the last block is written and then read: the read returns the new value
        // and the stored values next to it
        Storage.SetVal(11, TMem(TStr("changed-11"))); ExpectedV[11] = "changed-11";
        EXPECT_STREQ(ExpectedV[11].CStr(), GetInMemStorageVal(Storage, 11).CStr());
        EXPECT_STREQ(ExpectedV[10].CStr(), GetInMemStorageVal(Storage, 10).CStr());
    }
    CheckInMemStorage(FPath, ExpectedV);
    TDir::DelNonEmptyDir(FPath);
}

// AddVal into the partly filled last block, with no read of that block: the
// values the block already had must be saved as they were
TEST(StorageFixesTests, InMemStorageLazyAddValKeepsPartlyFilledLastBlock)
{
    const TStr FPath = "./storage_fixes_inmem_addval/";
    const int Vals = 12; // the last block holds 2 of its 5 values
    CreateInMemStorage(FPath, Vals);
    TStrV ExpectedV = GetInMemValV(Vals);
    {
        PBlobBs BlobBs = TMBlobBs::New(FPath + "blobs", faUpdate);
        TStorage::TInMemStorage Storage(FPath + "storage", BlobBs, faUpdate, true);
        EXPECT_EQ((uint64)12, Storage.AddVal(TMem(TStr("added-12")))); ExpectedV.Add("added-12");
    }
    CheckInMemStorage(FPath, ExpectedV);
    TDir::DelNonEmptyDir(FPath);
}

// the same, and the block is read before it is saved: the block in memory is
// then longer than its blob on disk. More values are added until a new block starts
TEST(StorageFixesTests, InMemStorageLazyAddValThenReadOfTheBlock)
{
    const TStr FPath = "./storage_fixes_inmem_addread/";
    const int Vals = 12;
    CreateInMemStorage(FPath, Vals);
    TStrV ExpectedV = GetInMemValV(Vals);
    {
        PBlobBs BlobBs = TMBlobBs::New(FPath + "blobs", faUpdate);
        TStorage::TInMemStorage Storage(FPath + "storage", BlobBs, faUpdate, true);
        for (int ValN = Vals; ValN < Vals + 4; ValN++) {
            const TStr Val = TStr::Fmt("added-%d", ValN);
            EXPECT_EQ((uint64)ValN, Storage.AddVal(TMem(Val))); ExpectedV.Add(Val);
            EXPECT_STREQ(ExpectedV[10].CStr(), GetInMemStorageVal(Storage, 10).CStr());
            EXPECT_STREQ(Val.CStr(), GetInMemStorageVal(Storage, ValN).CStr());
        }
        EXPECT_EQ((uint64)(Vals + 4), Storage.Len());
    }
    CheckInMemStorage(FPath, ExpectedV);
    TDir::DelNonEmptyDir(FPath);
}

// AddVal that starts a new block has no block to load: an empty storage, and a
// storage whose last block is full
TEST(StorageFixesTests, InMemStorageLazyAddValStartsNewBlock)
{
    const TStr FPath = "./storage_fixes_inmem_newblock/";
    for (const int Vals : { 0, 2 * InMemBlockSize }) {
        CreateInMemStorage(FPath, Vals);
        TStrV ExpectedV = GetInMemValV(Vals);
        {
            PBlobBs BlobBs = TMBlobBs::New(FPath + "blobs", faUpdate);
            TStorage::TInMemStorage Storage(FPath + "storage", BlobBs, faUpdate, true);
            EXPECT_EQ((uint64)Vals, Storage.AddVal(TMem(TStr("added")))); ExpectedV.Add("added");
        }
        CheckInMemStorage(FPath, ExpectedV);
    }
    TDir::DelNonEmptyDir(FPath);
}

// after the first block was deleted the value ids no longer start at 0: the
// writes must load the block of the value's position, not of its id
TEST(StorageFixesTests, InMemStorageLazyWritesAfterDelVals)
{
    const TStr FPath = "./storage_fixes_inmem_delvals/";
    CreateInMemStorage(FPath, 12);
    {
        // deletes the values 0-5: the first block is dropped, value 5 stays in its block
        PBlobBs BlobBs = TMBlobBs::New(FPath + "blobs", faUpdate);
        TStorage::TInMemStorage Storage(FPath + "storage", BlobBs, faUpdate);
        Storage.DelVals(6);
        EXPECT_EQ((uint64)6, Storage.GetFirstValId());
    }
    TStrV ExpectedV;
    for (int ValN = 6; ValN < 12; ValN++) { ExpectedV.Add(GetInMemVal(ValN)); }
    {
        PBlobBs BlobBs = TMBlobBs::New(FPath + "blobs", faUpdate);
        TStorage::TInMemStorage Storage(FPath + "storage", BlobBs, faUpdate, true);
        Storage.SetVal(8, TMem(TStr("changed-8"))); ExpectedV[8 - 6] = "changed-8";
        EXPECT_EQ((uint64)12, Storage.AddVal(TMem(TStr("added-12")))); ExpectedV.Add("added-12");
    }
    CheckInMemStorage(FPath, ExpectedV, 6);
    TDir::DelNonEmptyDir(FPath);
}
