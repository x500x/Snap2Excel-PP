// Fast, zero-external-dependency C++17 unit tests for Snap2Excel-PP core modules.
// Build & run in ~2 seconds with MSVC /W4 /WX (no ONNX/OpenCV/PDFium binaries required).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "atomic_export.h"
#include "batch_state.h"
#include "binary_delta.h"
#include "doc_docx.h"
#include "export_formats.h"
#include "financial_value.h"
#include "github_direct.h"
#include "vlm_policy.h"
#include "miniz.h"
#include "ooxml_common.h"
#include "pdf_merge.h"
#include "proofread_engine.h"
#include "table_candidates.h"
#include "workspace_io.h"
#include "workspace_state.h"
#include "xlsx.h"
#include "yaml_lite.h"

namespace {

int gPassed = 0;
int gFailed = 0;

void check(bool cond, const char* expr, int line) {
  if (cond) {
    ++gPassed;
  } else {
    ++gFailed;
    std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
  }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void appendLe32(std::vector<uint8_t>& buf, uint32_t v) {
  for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void appendLe64(std::vector<uint8_t>& buf, uint64_t v) {
  for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void testOoxmlSanitizeAndZip() {
  using namespace tr::ooxml;

  CHECK(colName(0) == "A");
  CHECK(colName(25) == "Z");
  CHECK(colName(26) == "AA");
  CHECK(colName(701) == "ZZ");
  CHECK(colName(702) == "AAA");

  // Illegal XML 1.0 control bytes (0x00, 0x07, 0x1F) stripped; 0x0B/0x0C normalized to \n;
  // valid Chinese UTF-8 preserved; lone invalid UTF-8 continuation byte 0xFF stripped.
  std::string dirty = std::string("表\x00头", 7) + "\x07" + "A\x0B" + "B\x0C" + "C\x1F" + "\xFF" + "正常";
  std::string clean = sanitizeXmlText(dirty);
  CHECK(clean == "表头A\nB\nC正常");

  std::string esc = xmlEscape("A&B<C>\"D\"'E'\n\x01Z");
  CHECK(esc == "A&amp;B&lt;C&gt;&quot;D&quot;&apos;E&apos;&#10;Z");

  // Stored ZIP round-trip verified through miniz
  std::vector<ZipEntry> entries = {
      {"hello.txt", "Snap2Excel-PP ZIP test"},
      {"nested/utf8.txt", "中文内容校验 12345"},
  };
  std::string zipBytes = buildZipBytes(entries);
  mz_zip_archive za{};
  CHECK(mz_zip_reader_init_mem(&za, zipBytes.data(), zipBytes.size(), 0) != 0);
  CHECK(mz_zip_reader_get_num_files(&za) == 2);
  size_t sz = 0;
  void* ptr = mz_zip_reader_extract_file_to_heap(&za, "nested/utf8.txt", &sz, 0);
  CHECK(ptr != nullptr && std::string(static_cast<const char*>(ptr), sz) == "中文内容校验 12345");
  mz_free(ptr);
  mz_zip_reader_end(&za);
}

void testBinaryDeltaPatcher() {
  const std::string oldStr = "ABCDEFGHIJKLMNOP";  // 16 bytes
  // Target: "ABCD" (COPY 0,4) + "-XY-" (ADD 4) + "FGHJ" (DIFF_COPY from "EFGH" +1,+1,+1,+2)
  std::vector<uint8_t> delta = {'S', '2', 'E', 'D'};
  appendLe32(delta, 1);   // version 1
  appendLe64(delta, 16);  // old_size
  appendLe64(delta, 12);  // new_size

  // OP_COPY offset=0 len=4 -> "ABCD"
  delta.push_back(tr::delta::kOpCopy);
  appendLe64(delta, 0);
  appendLe32(delta, 4);

  // OP_ADD len=4 "-XY-"
  delta.push_back(tr::delta::kOpAdd);
  appendLe32(delta, 4);
  delta.insert(delta.end(), {'-', 'X', 'Y', '-'});

  // OP_DIFF_COPY offset=4 ("EFGH") len=4 diff={1,1,1,2} -> "FGHJ"
  delta.push_back(tr::delta::kOpDiffCopy);
  appendLe64(delta, 4);
  appendLe32(delta, 4);
  delta.insert(delta.end(), {1, 1, 1, 2});

  delta.push_back(tr::delta::kOpEnd);

  std::string outNew, err;
  CHECK(tr::delta::applyBinaryDeltaMem(reinterpret_cast<const uint8_t*>(oldStr.data()),
                                       oldStr.size(), delta.data(), delta.size(), outNew, err));
  CHECK(err.empty());
  CHECK(outNew == "ABCD-XY-FGHJ");

  // Reject wrong old_size
  CHECK(!tr::delta::applyBinaryDeltaMem(reinterpret_cast<const uint8_t*>(oldStr.data()),
                                        oldStr.size() - 1, delta.data(), delta.size(), outNew,
                                        err));
  CHECK(!err.empty());

  // Reject bad magic
  std::vector<uint8_t> badMagic = delta;
  badMagic[0] = 'X';
  CHECK(!tr::delta::applyBinaryDeltaMem(reinterpret_cast<const uint8_t*>(oldStr.data()),
                                        oldStr.size(), badMagic.data(), badMagic.size(), outNew,
                                        err));
}

void testYamlLiteParser() {
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "snap2excel_ut";
  std::filesystem::create_directories(tmpDir);
  const std::filesystem::path ymlPath = tmpDir / "inference_test.yml";

  const std::string ymlContent =
      "\xEF\xBB\xBF"  // UTF-8 BOM
      "---\n"
      "Global:\n"
      "  model_name: SLANet_plus # inline comment\n"
      "  thresh: 0.3\n"
      "  max_side: 960\n"
      "PostProcess:\n"
      "  character_dict:\n"
      "  - 'a''b'\n"
      "  - \"#not_a_comment\"\n"
      "  - 表格\n";
  {
    std::ofstream out(ymlPath, std::ios::binary);
    out.write(ymlContent.data(), static_cast<std::streamsize>(ymlContent.size()));
  }

  auto root = tr::loadYaml(ymlPath.string());
  CHECK(root != nullptr && root->has("Global") && root->has("PostProcess"));
  CHECK(root->at("Global").at("model_name").str() == "SLANet_plus");
  CHECK(std::abs(root->at("Global").at("thresh").num() - 0.3) < 1e-9);
  CHECK(root->at("Global").at("max_side").integer() == 960);

  const auto& dict = root->at("PostProcess").at("character_dict");
  CHECK(dict.kind == tr::YamlNode::kSeq && dict.seq.size() == 3);
  CHECK(dict.seq[0]->str() == "a'b");
  CHECK(dict.seq[1]->str() == "#not_a_comment");
  CHECK(dict.seq[2]->str() == "表格");
}

void testSmartNumberParsing() {
  using tr::xlsx_detail::tryParseExcelNumber;

  auto p1 = tryParseExcelNumber("42");
  CHECK(p1.ok && std::abs(p1.value - 42.0) < 1e-9 && !p1.isPercent && !p1.hasCommaOrCurrency);

  auto p2 = tryParseExcelNumber("1,234.56");
  CHECK(p2.ok && std::abs(p2.value - 1234.56) < 1e-9 && p2.hasCommaOrCurrency);

  auto p3 = tryParseExcelNumber("12.5%");
  CHECK(p3.ok && std::abs(p3.value - 0.125) < 1e-9 && p3.isPercent);

  auto p4 = tryParseExcelNumber("-¥100");
  CHECK(p4.ok && std::abs(p4.value + 100.0) < 1e-9 && p4.hasCommaOrCurrency);

  auto p5 = tryParseExcelNumber("-$12.50");
  CHECK(p5.ok && std::abs(p5.value + 12.50) < 1e-9 && p5.hasCommaOrCurrency);

  auto p6 = tryParseExcelNumber("¥-88.50");
  CHECK(p6.ok && std::abs(p6.value + 88.50) < 1e-9 && p6.hasCommaOrCurrency);

  auto p7 = tryParseExcelNumber("+￥1,000");
  CHECK(p7.ok && std::abs(p7.value - 1000.0) < 1e-9 && p7.hasCommaOrCurrency &&
        p7.currency == tr::xlsx_detail::CurrencyKind::Cny);

  // Preserved currencies & accounting bracketed negatives.
  auto pEur = tryParseExcelNumber("€88.50");
  CHECK(pEur.ok && std::abs(pEur.value - 88.50) < 1e-9 &&
        pEur.currency == tr::xlsx_detail::CurrencyKind::Eur && pEur.hasDecimals);
  auto pGbp = tryParseExcelNumber("£42");
  CHECK(pGbp.ok && std::abs(pGbp.value - 42.0) < 1e-9 &&
        pGbp.currency == tr::xlsx_detail::CurrencyKind::Gbp && !pGbp.hasDecimals);
  auto pHkd = tryParseExcelNumber("HK$900.00");
  CHECK(pHkd.ok && std::abs(pHkd.value - 900.0) < 1e-9 &&
        pHkd.currency == tr::xlsx_detail::CurrencyKind::Hkd);
  auto pAcc1 = tryParseExcelNumber("(1,234.50)");
  CHECK(pAcc1.ok && std::abs(pAcc1.value + 1234.50) < 1e-9 && pAcc1.isAccountingNeg);
  auto pAcc2 = tryParseExcelNumber("$(500.00)");
  CHECK(pAcc2.ok && std::abs(pAcc2.value + 500.0) < 1e-9 && pAcc2.isAccountingNeg &&
        pAcc2.currency == tr::xlsx_detail::CurrencyKind::Usd);
  auto pAcc3 = tryParseExcelNumber("($250)");
  CHECK(pAcc3.ok && std::abs(pAcc3.value + 250.0) < 1e-9 && pAcc3.isAccountingNeg &&
        pAcc3.currency == tr::xlsx_detail::CurrencyKind::Usd);

  // Native Excel dates (ISO / slash / dot / Chinese) with strict calendar validation.
  auto d1 = tryParseExcelNumber("2026-03-15");
  CHECK(d1.ok && d1.isDate && std::abs(d1.value - 46096.0) < 1e-9);
  auto d2 = tryParseExcelNumber("2026/3/15");
  CHECK(d2.ok && d2.isDate && std::abs(d2.value - 46096.0) < 1e-9);
  auto d3 = tryParseExcelNumber("2026.03.15");
  CHECK(d3.ok && d3.isDate && std::abs(d3.value - 46096.0) < 1e-9);
  auto d4 = tryParseExcelNumber("2026年3月15日");
  CHECK(d4.ok && d4.isDate && std::abs(d4.value - 46096.0) < 1e-9);
  auto d1900 = tryParseExcelNumber("1900-01-01");
  CHECK(d1900.ok && d1900.isDate && std::abs(d1900.value - 1.0) < 1e-9);
  auto dMar = tryParseExcelNumber("1900-03-01");
  CHECK(dMar.ok && dMar.isDate && std::abs(dMar.value - 61.0) < 1e-9);
  auto dLeap = tryParseExcelNumber("2000-02-29");
  CHECK(dLeap.ok && dLeap.isDate);
  CHECK(!tryParseExcelNumber("2025-02-29").ok);
  CHECK(!tryParseExcelNumber("2026-13-01").ok);

  // Leading-zero codes and >=12-digit IDs must stay text.
  CHECK(!tryParseExcelNumber("00123").ok);
  CHECK(!tryParseExcelNumber("138001380001").ok);
  CHECK(!tryParseExcelNumber("abc").ok);
  CHECK(!tryParseExcelNumber("").ok);
}

void testCommercialXlsxStyleAndSumAudit() {
  std::vector<std::vector<std::string>> rows = {
      {"项目/日期", "金额(¥)", "支出($)", "增长率", "日期"},
      {"一月销售", "¥1,000.00", "$(200.00)", "12.5%", "2026-01-31"},
      {"二月销售", "¥2,500.00", "$(300.00)", "15.0%", "2026-02-28"},
      {"合计", "¥3,500.00", "$(550.00)", "27.5%", ""},
  };
  auto audit = tr::xlsx_detail::auditSheetSums(rows);
  bool foundExact = false, foundMismatch = false, flaggedRate = false;
  for (const auto& a : audit) {
    if (a.row == 3 && a.col == 1) {
      foundExact = a.exactMatch && !a.mismatch && a.formula == "SUM(B2:B3)";
    } else if (a.row == 3 && a.col == 2) {
      foundMismatch = a.mismatch && !a.exactMatch;
    } else if (a.col == 3) {
      flaggedRate = true;
    }
  }
  CHECK(foundExact);
  CHECK(foundMismatch);
  CHECK(!flaggedRate);

  // Build commercial styled workbook with source colors, diagonal header, freeze, print, and low-conf.
  std::vector<std::vector<tr::CellVisualStyle>> styles(4, std::vector<tr::CellVisualStyle>(5));
  for (int c = 0; c < 5; ++c) {
    styles[0][(size_t)c].hasFill = true;
    styles[0][(size_t)c].fillRgb = 0x1E3A8Au;
    styles[0][(size_t)c].hasFontColor = true;
    styles[0][(size_t)c].fontRgb = 0xFFFFFFu;
    styles[0][(size_t)c].bold = true;
    styles[0][(size_t)c].hasExplicitBorders = true;
    styles[0][(size_t)c].borderMask = (c == 0) ? 0x1Fu : 0x05u;  // diagonalDown on A1, top+bottom on rest
  }
  std::vector<std::vector<float>> conf(4, std::vector<float>(5, 0.98f));
  conf[1][0] = 0.70f;  // low-confidence cell

  tr::XlsxOptions richOpt;
  richOpt.smartTypes = true;
  richOpt.visualStyle = true;
  richOpt.verifySums = true;
  richOpt.highlightLowConf = true;
  richOpt.freezeHeader = true;
  richOpt.printFitWidth = true;
  const std::string richBytes =
      tr::buildXlsxBytes(rows, "Finance", nullptr, nullptr, richOpt, nullptr, &styles, &conf);
  CHECK(richBytes.size() > 800 && richBytes[0] == 'P' && richBytes[1] == 'K');
  CHECK(richBytes.find("<numFmts") != std::string::npos);
  CHECK(richBytes.find("yyyy-mm-dd") != std::string::npos);
  CHECK(richBytes.find("<f>SUM(B2:B3)</f>") != std::string::npos);
  CHECK(richBytes.find("FF1E3A8A") != std::string::npos);  // source navy fill
  CHECK(richBytes.find("FFFFFFFF") != std::string::npos);  // white header font
  CHECK(richBytes.find("FFFEE2E2") != std::string::npos);  // coral sum-mismatch fill
  CHECK(richBytes.find("FFFDE8E8") != std::string::npos);  // low-conf highlight fill
  CHECK(richBytes.find("diagonalDown=\"1\"") != std::string::npos);
  CHECK(richBytes.find("state=\"frozen\"") != std::string::npos);
  CHECK(richBytes.find("fitToPage=\"1\"") != std::string::npos);

  // Default XlsxOptions{} must remain lean and Golden bit-compatible (no numFmts/pane/formulas).
  const std::string plainBytes = tr::buildXlsxBytes(rows, "Plain");
  CHECK(plainBytes.find("<numFmts") == std::string::npos);
  CHECK(plainBytes.find("state=\"frozen\"") == std::string::npos);
  CHECK(plainBytes.find("<f>SUM(") == std::string::npos);
}

void testXlsxGenerationAndSheetNames() {
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "snap2excel_ut";
  std::filesystem::create_directories(tmpDir);
  const std::string outPath = (tmpDir / "multi.xlsx").string();

  std::vector<std::vector<std::string>> rows1 = {
      {"Item", "Amount"},
      {"A", "-¥100"},
      {"B", "12.5%"},
  };
  std::vector<std::vector<std::string>> rows2 = {
      {"Col1", "Col2"},
      {"<xml>&\"'", "00123"},
  };
  tr::SheetSpec s1{"History", &rows1, nullptr, nullptr, nullptr};
  tr::SheetSpec s2{"Bad:Name/With?Invalid*Chars[1234567890]", &rows2, nullptr, nullptr, nullptr};
  tr::SheetSpec s3{"Bad:Name/With?Invalid*Chars[1234567890]", &rows2, nullptr, nullptr, nullptr};

  tr::XlsxOptions opt;
  opt.smartTypes = true;
  opt.visualStyle = true;
  tr::writeXlsxMultiSheet(outPath, {s1, s2, s3}, opt);

  std::ifstream in(outPath, std::ios::binary);
  std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(bytes.size() > 500);
  CHECK(bytes[0] == 'P' && bytes[1] == 'K');
  CHECK(bytes.find("<v>-100</v>") != std::string::npos);
  CHECK(bytes.find("<v>0.125</v>") != std::string::npos);
  CHECK(bytes.find("&lt;xml&gt;&amp;&quot;&apos;") != std::string::npos);
  // Reserved name "History" must be sanitized to Sheet1.
  CHECK(bytes.find("name=\"History\"") == std::string::npos);
  CHECK(bytes.find("name=\"Sheet1\"") != std::string::npos);
}

void testMarkdownAndTextExport() {
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "snap2excel_ut";
  std::filesystem::create_directories(tmpDir);
  const std::string mdPath = (tmpDir / "t.md").string();
  const std::string txtPath = (tmpDir / "t.txt").string();

  std::vector<std::vector<std::string>> rows = {
      {"Col|1", "Col2"},
      {"Line1\nLine2", "Val"},
  };
  tr::SheetSpec spec{"Sheet1", &rows, nullptr, nullptr, nullptr};
  tr::writeMarkdownTables(mdPath, {spec});
  tr::writePlainTextTables(txtPath, {spec});

  std::ifstream mdIn(mdPath, std::ios::binary);
  std::string md((std::istreambuf_iterator<char>(mdIn)), std::istreambuf_iterator<char>());
  CHECK(md.find("Col\\|1") != std::string::npos);
  CHECK(md.find("Line1<br>Line2") != std::string::npos);

  std::ifstream txtIn(txtPath, std::ios::binary);
  std::string txt((std::istreambuf_iterator<char>(txtIn)), std::istreambuf_iterator<char>());
  CHECK(txt.find("Col|1\tCol2") != std::string::npos);
}

void testDocxTableAndChartOoxml() {
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "snap2excel_ut";
  std::filesystem::create_directories(tmpDir);
  const std::string docxPath = (tmpDir / "rich.docx").string();

  tr::RichDocument doc;
  {
    tr::DocBlock h;
    h.kind = tr::DocBlock::Kind::Paragraph;
    h.para.text = "Quarterly Report";
    h.para.headingLevel = 1;
    h.para.fontSizePt = 16.0;
    h.para.bold = true;
    doc.blocks.push_back(std::move(h));
  }
  {
    tr::DocBlock p;
    p.kind = tr::DocBlock::Kind::Paragraph;
    p.para.text = "Note: Revenue grew 18% YoY.";
    p.para.fontSizePt = 10.5;
    p.para.runs = {
        {"Note: ", 10.5, true, false, false, "1F4E79"},
        {"Revenue grew ", 10.5, false, false, false, ""},
        {"18% YoY.", 10.5, false, true, true, "C00000"},
    };
    doc.blocks.push_back(std::move(p));
  }
  {
    tr::DocBlock li;
    li.kind = tr::DocBlock::Kind::Paragraph;
    li.para.text = "1. Key highlight item with hanging indent";
    li.para.fontSizePt = 10.5;
    li.para.leftIndentChars = 2.0;
    li.para.firstLineChars = -2.0;
    doc.blocks.push_back(std::move(li));
  }
  {
    tr::DocBlock t;
    t.kind = tr::DocBlock::Kind::Table;
    t.table.grid = {
        {"Header", "", "Notes"},
        {"R1C1", "R1C2", "Memo"},
        {"R2C1", "R2C2", ""},
    };
    t.table.spans.assign(3, std::vector<tr::CellSpan>(3));
    t.table.spans[0][0].colspan = 2;
    t.table.spans[0][1].anchorRow = 0;
    t.table.spans[0][1].anchorCol = 0;
    t.table.spans[1][2].rowspan = 2;
    t.table.spans[2][2].anchorRow = 1;
    t.table.spans[2][2].anchorCol = 2;
    doc.blocks.push_back(std::move(t));
  }
  {
    tr::DocBlock c;
    c.kind = tr::DocBlock::Kind::Chart;
    c.chart.type = tr::ChartType::Bar;
    c.chart.title = "Revenue";
    c.chart.categories = {"Q1", "Q2", "Q3"};
    c.chart.series.push_back({"2026", {100.0, 150.0, 200.0}, "3380CC"});
    c.chart.confidence = 0.95;
    doc.blocks.push_back(std::move(c));
  }

  tr::DocWriteStats stats = tr::writeRichDocx(docxPath, doc);
  CHECK(stats.headings == 1);
  CHECK(stats.paragraphs == 2);
  CHECK(stats.tables == 1);
  CHECK(stats.editableCharts == 1);

  std::ifstream in(docxPath, std::ios::binary);
  std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(bytes.size() > 1000);
  CHECK(bytes[0] == 'P' && bytes[1] == 'K');
  CHECK(bytes.find("word/embeddings/Microsoft_Excel_Worksheet1.xlsx") != std::string::npos);
  CHECK(bytes.find("footer1.xml") == std::string::npos);
}

void testDocxLayoutAndSectionSwitching() {
  const std::string docxPath =
      (std::filesystem::temp_directory_path() / "snap2excel_unit_test_layout.docx").string();
  tr::RichDocument doc;
  doc.pageWidthPt = 595.28;
  doc.pageHeightPt = 841.89;

  {
    tr::DocBlock b;
    b.kind = tr::DocBlock::Kind::Paragraph;
    b.para.headingLevel = 1;
    b.para.align = tr::CellAlign::Center;
    b.para.text = "2026年度工作通知";
    doc.blocks.push_back(std::move(b));
  }
  {
    tr::DocBlock b;
    b.kind = tr::DocBlock::Kind::Paragraph;
    b.para.justify = true;
    b.para.firstLineChars = 2.0;
    b.para.fontSizePt = 12.0;
    b.para.text = "这是一段用于验证两端对齐和首行缩进两字符的正文段落内容。";
    doc.blocks.push_back(std::move(b));
  }
  {
    tr::DocBlock t;
    t.kind = tr::DocBlock::Kind::Table;
    t.table.grid = {
        {"姓名", "张三", "性别", "男", "出生年月", "1990.05"},
        {"项目简介", "用于验证键值表单表头不被误着色", "", "", "", ""},
        {"备注", "无", "", "", "", ""},
    };
    t.table.spans.assign(3, std::vector<tr::CellSpan>(6));
    for (int r = 1; r <= 2; ++r) {
      t.table.spans[static_cast<size_t>(r)][1].colspan = 5;
      for (int c = 2; c < 6; ++c) {
        t.table.spans[static_cast<size_t>(r)][static_cast<size_t>(c)].anchorRow = r;
        t.table.spans[static_cast<size_t>(r)][static_cast<size_t>(c)].anchorCol = 1;
      }
    }
    doc.blocks.push_back(std::move(t));
  }
  {
    tr::DocBlock pb;
    pb.kind = tr::DocBlock::Kind::PageBreak;
    pb.nextPageWidthPt = 841.89;
    pb.nextPageHeightPt = 595.28;
    doc.blocks.push_back(std::move(pb));
  }
  {
    tr::DocBlock t;
    t.kind = tr::DocBlock::Kind::Table;
    t.table.grid = {
        {"序号", "部门", "总数", "已完成", "进行中", "完成率", "负责人", "备注"},
        {"1", "研发部", "20", "18", "2", "90%", "李四", "正常"},
        {"2", "测试部", "15", "15", "0", "100%", "王五", "完成"},
    };
    doc.blocks.push_back(std::move(t));
  }

  tr::DocWriteStats stats = tr::writeRichDocx(docxPath, doc);
  CHECK(stats.headings == 1);
  CHECK(stats.paragraphs == 1);
  CHECK(stats.tables == 2);

  std::ifstream in(docxPath, std::ios::binary);
  std::string zipBytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  mz_zip_archive za{};
  CHECK(mz_zip_reader_init_mem(&za, zipBytes.data(), zipBytes.size(), 0) != 0);
  size_t xmlSize = 0;
  void* xmlPtr = mz_zip_reader_extract_file_to_heap(&za, "word/document.xml", &xmlSize, 0);
  CHECK(xmlPtr != nullptr && xmlSize > 0);
  std::string xml(static_cast<const char*>(xmlPtr), xmlSize);
  mz_free(xmlPtr);
  mz_zip_reader_end(&za);

  CHECK(xml.find("w:jc w:val=\"both\"") != std::string::npos);
  CHECK(xml.find("w:firstLine=\"480\"") != std::string::npos);
  CHECK(xml.find("w:firstLineChars=\"200\"") != std::string::npos);
  CHECK(xml.find("<w:tblLayout w:type=\"fixed\"") != std::string::npos);
  const size_t firstHdr = xml.find("<w:tblHeader");
  const size_t secondTbl = xml.find("<w:tbl>", xml.find("<w:tbl>") + 1);
  CHECK(firstHdr != std::string::npos && secondTbl != std::string::npos && firstHdr > secondTbl);
  CHECK(xml.find("<w:pgSz w:w=\"11906\" w:h=\"16838\"") != std::string::npos);
  CHECK(xml.find("w:orient=\"landscape\"") != std::string::npos);
}

void testDocxOmmlFormulaOoxml() {
  const std::string docxPath =
      (std::filesystem::temp_directory_path() / "snap2excel_unit_test_formula.docx").string();
  tr::RichDocument doc;
  {
    tr::DocBlock f;
    f.kind = tr::DocBlock::Kind::Formula;
    f.formula.display = true;
    f.formula.latex = "[ \\frac{-b \\pm \\sqrt{b^{2} - 4ac}}{2a} = \\sum_{i=1}^{n} \\alpha_i ]";
    doc.blocks.push_back(std::move(f));
  }
  tr::DocWriteStats stats = tr::writeRichDocx(docxPath, doc);
  CHECK(stats.formulas == 1);

  std::ifstream in(docxPath, std::ios::binary);
  std::string zipBytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  mz_zip_archive za{};
  CHECK(mz_zip_reader_init_mem(&za, zipBytes.data(), zipBytes.size(), 0) != 0);
  size_t xmlSize = 0;
  void* xmlPtr = mz_zip_reader_extract_file_to_heap(&za, "word/document.xml", &xmlSize, 0);
  CHECK(xmlPtr != nullptr && xmlSize > 0);
  std::string xml(static_cast<const char*>(xmlPtr), xmlSize);
  mz_free(xmlPtr);
  mz_zip_reader_end(&za);

  CHECK(xml.find("<m:oMathPara") != std::string::npos);
  CHECK(xml.find("<m:f><m:num>") != std::string::npos);
  CHECK(xml.find("<m:rad>") != std::string::npos);
  CHECK(xml.find("<m:sSup>") != std::string::npos);
  CHECK(xml.find("<m:nary>") != std::string::npos);
  CHECK(xml.find("\xCE\xB1") != std::string::npos);
}

void testDocxScannedRichFeaturesOoxml() {
  const std::string docxPath =
      (std::filesystem::temp_directory_path() / "snap2excel_unit_test_scanned_rich.docx").string();
  tr::RichDocument doc;
  doc.headerText = "Journal of Document Intelligence (2026)";
  doc.showPageNumbers = true;

  // 1) Heading with outlineLvl, keepWithNext, color, and bottom divider rule.
  {
    tr::DocBlock h;
    h.kind = tr::DocBlock::Kind::Paragraph;
    h.para.headingLevel = 1;
    h.para.bold = true;
    h.para.keepWithNext = true;
    h.para.align = tr::CellAlign::Center;
    h.para.fontSizePt = 18.0;
    h.para.bottomBorderHex = "BC1413";
    h.para.bottomBorderPt = 1.5;
    h.para.text = "扫描文档高保真排版测试";
    h.para.runs.push_back({"扫描文档高保真排版测试", 18.0, true, false, false, "B81515", false});
    doc.blocks.push_back(std::move(h));
  }
  // 2) Mixed paragraph with inline OMML equation + expanded LaTeX commands.
  {
    tr::DocBlock p;
    p.kind = tr::DocBlock::Kind::Paragraph;
    p.para.fontSizePt = 11.0;
    p.para.text = "对任意实数空间成立";
    p.para.runs.push_back({"对任意 ", 11.0, false, false, false, "", false});
    p.para.runs.push_back({"x \\in \\mathbb{R}, \\binom{n}{k} = \\widehat{y}", 11.0, false, false, false, "", true});
    p.para.runs.push_back({" 成立。", 11.0, false, false, false, "", false});
    doc.blocks.push_back(std::move(p));
  }
  // 3) Academic three-line booktabs table with custom header fill.
  {
    tr::DocBlock t;
    t.kind = tr::DocBlock::Kind::Table;
    t.table.borderStyle = tr::TableBorderStyle::ThreeLine;
    t.table.headerFillHex = "E8F0FA";
    t.table.grid = {
        {"模型", "准确率", "耗时"},
        {"A", "99.1%", "1.2s"},
        {"B", "99.4%", "1.8s"},
    };
    doc.blocks.push_back(std::move(t));
  }
  // 4) Continuous 2-column section + explicit column break + tagged display equation.
  {
    tr::DocBlock sc;
    sc.kind = tr::DocBlock::Kind::SectionColumns;
    sc.nextColumnCount = 2;
    sc.colSpaceTwips = 360;
    doc.blocks.push_back(std::move(sc));
  }
  {
    tr::DocBlock l;
    l.kind = tr::DocBlock::Kind::Paragraph;
    l.para.text = "左栏正文内容。";
    doc.blocks.push_back(std::move(l));
  }
  {
    tr::DocBlock cb;
    cb.kind = tr::DocBlock::Kind::ColumnBreak;
    doc.blocks.push_back(std::move(cb));
  }
  {
    tr::DocBlock r;
    r.kind = tr::DocBlock::Kind::Paragraph;
    r.para.text = "右栏正文内容。";
    doc.blocks.push_back(std::move(r));
  }
  {
    tr::DocBlock f;
    f.kind = tr::DocBlock::Kind::Formula;
    f.formula.display = true;
    f.formula.latex = "\\overrightarrow{v} = \\underline{x} \\tag{1}";
    doc.blocks.push_back(std::move(f));
  }

  tr::DocWriteStats stats = tr::writeRichDocx(docxPath, doc);
  CHECK(stats.headings == 1);
  CHECK(stats.paragraphs == 3);
  CHECK(stats.tables == 1);
  CHECK(stats.formulas == 2);  // 1 inline + 1 display formula

  std::ifstream in(docxPath, std::ios::binary);
  std::string zipBytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  mz_zip_archive za{};
  CHECK(mz_zip_reader_init_mem(&za, zipBytes.data(), zipBytes.size(), 0) != 0);
  auto readEntry = [&](const char* name) -> std::string {
    size_t sz = 0;
    void* ptr = mz_zip_reader_extract_file_to_heap(&za, name, &sz, 0);
    if (!ptr) return {};
    std::string s(static_cast<const char*>(ptr), sz);
    mz_free(ptr);
    return s;
  };
  const std::string docXml = readEntry("word/document.xml");
  const std::string hdrXml = readEntry("word/header1.xml");
  const std::string ftrXml = readEntry("word/footer1.xml");
  const std::string relsXml = readEntry("word/_rels/document.xml.rels");
  mz_zip_reader_end(&za);

  CHECK(docXml.find("<w:outlineLvl w:val=\"0\"/>") != std::string::npos);
  CHECK(docXml.find("<w:keepNext/>") != std::string::npos);
  CHECK(docXml.find("w:color=\"BC1413\"") != std::string::npos);
  CHECK(docXml.find("<m:oMath>") != std::string::npos);
  CHECK(docXml.find("\xE2\x84\x9D") != std::string::npos);  // ℝ (\mathbb{R})
  CHECK(docXml.find("<w:insideV w:val=\"none\"") != std::string::npos);
  CHECK(docXml.find("w:fill=\"E8F0FA\"") != std::string::npos);
  CHECK(docXml.find("<w:type w:val=\"continuous\"/>") != std::string::npos);
  CHECK(docXml.find("<w:cols w:num=\"2\" w:space=\"360\"/>") != std::string::npos);
  CHECK(docXml.find("<w:br w:type=\"column\"/>") != std::string::npos);
  CHECK(docXml.find("  (1)") != std::string::npos);
  CHECK(hdrXml.find("Journal of Document Intelligence") != std::string::npos);
  CHECK(ftrXml.find("PAGE") != std::string::npos);
  CHECK(ftrXml.find("NUMPAGES") != std::string::npos);
  CHECK(relsXml.find("header1.xml") != std::string::npos);
  CHECK(relsXml.find("footer1.xml") != std::string::npos);
  CHECK(relsXml.find("numbering.xml") == std::string::npos);
  CHECK(relsXml.find("footnotes.xml") == std::string::npos);
}

void testDocxCommercialTypographyAndFootnotesOoxml() {
  namespace fs = std::filesystem;
  const std::string docxPath = (fs::temp_directory_path() / "s2e_unit_commercial.docx").string();
  std::error_code ec;
  fs::remove(docxPath, ec);

  tr::RichDocument doc;
  doc.defaultFontCjk = "FangSong";
  doc.defaultFontLatin = "Times New Roman";
  doc.footnotes.push_back({1, "数据来源：2026 年度国家绿色算力能效白皮书。"});

  // 1) Shaded hero BannerCard with side PNG image
  {
    tr::DocBlock b;
    b.kind = tr::DocBlock::Kind::BannerCard;
    b.banner.fillHex = "1E4E8C";
    tr::DocParagraph titleP;
    titleP.headingLevel = 1;
    titleP.fontSizePt = 18.0;
    titleP.bold = true;
    titleP.text = "Snap2Excel-PP 商业版面还原引擎";
    titleP.runs.push_back({"Snap2Excel-PP 商业版面还原引擎", 18.0, true, false, false, "FFFFFF", false});
    b.banner.lines.push_back(std::move(titleP));
    // Minimal 1x1 PNG header bytes (just verifying media registration & rels/XML wiring)
    b.banner.sideImage.pngBytes = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    b.banner.sideImage.pixelW = 120;
    b.banner.sideImage.pixelH = 80;
    b.banner.sideImage.widthIn = 1.2;
    b.banner.sideImage.heightIn = 0.8;
    doc.blocks.push_back(std::move(b));
  }

  // 2) TOC entry with right-aligned dot-leader tab stop
  {
    tr::DocBlock b;
    b.kind = tr::DocBlock::Kind::Paragraph;
    b.para.text = "第一章 商业排版保真度评估";
    b.para.fontFamilyCjk = "SimSun";
    b.para.tocPageNum = "12";
    doc.blocks.push_back(std::move(b));
  }

  // 3) Inline styled runs: bold + crimson accent + subscript + superscript + strike + highlight + footnoteRef
  {
    tr::DocBlock b;
    b.kind = tr::DocBlock::Kind::Paragraph;
    b.para.text = "备注：CO2 排放降至 35 kWh/m2";
    tr::DocRun r0; r0.text = "备注："; r0.bold = true;
    tr::DocRun r1; r1.text = "CO";
    tr::DocRun r2; r2.text = "2"; r2.subscript = true;
    tr::DocRun r3; r3.text = " 排放降至 ";
    tr::DocRun r4; r4.text = "-18.6%"; r4.hexColor = "CC1818"; r4.highlightHex = "FFF2CC";
    tr::DocRun r5; r5.text = "（旧值）"; r5.strikethrough = true;
    tr::DocRun r6; r6.text = " 2"; r6.superscript = true;
    tr::DocRun r7; r7.footnoteId = 1;
    b.para.runs = {r0, r1, r2, r3, r4, r5, r6, r7};
    doc.blocks.push_back(std::move(b));
  }

  // 4) Native Word bulleted & numbered lists
  {
    tr::DocBlock b1;
    b1.kind = tr::DocBlock::Kind::Paragraph;
    b1.para.text = "项目符号列表第一条";
    b1.para.listStyle = tr::ListStyle::Bullet;
    b1.para.listLevel = 0;
    doc.blocks.push_back(std::move(b1));

    tr::DocBlock b2;
    b2.kind = tr::DocBlock::Kind::Paragraph;
    b2.para.text = "自动编号列表第一条";
    b2.para.listStyle = tr::ListStyle::Decimal;
    b2.para.listLevel = 1;
    doc.blocks.push_back(std::move(b2));
  }

  // 5) Stacked vertical bar chart (ChartType::BarStacked)
  {
    tr::DocBlock bc;
    bc.kind = tr::DocBlock::Kind::Chart;
    bc.chart.type = tr::ChartType::BarStacked;
    bc.chart.title = "季度能耗构成";
    bc.chart.categories = {"Q1", "Q2", "Q3"};
    bc.chart.series = {{"计算", {40.0, 45.0, 50.0}, "2B6CB0"},
                       {"制冷", {15.0, 14.0, 12.0}, "DD6B20"}};
    bc.chart.confidence = 0.88;
    doc.blocks.push_back(std::move(bc));
  }

  tr::DocWriteStats stats = tr::writeRichDocx(docxPath, doc);
  CHECK(stats.headings == 1);
  CHECK(stats.paragraphs == 4);
  CHECK(stats.images == 1);
  CHECK(stats.editableCharts == 1);

  std::ifstream in(docxPath, std::ios::binary);
  std::string zipBytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  mz_zip_archive za{};
  CHECK(mz_zip_reader_init_mem(&za, zipBytes.data(), zipBytes.size(), 0) != 0);
  auto readEntry = [&](const char* name) -> std::string {
    size_t sz = 0;
    void* ptr = mz_zip_reader_extract_file_to_heap(&za, name, &sz, 0);
    if (!ptr) return {};
    std::string s(static_cast<const char*>(ptr), sz);
    mz_free(ptr);
    return s;
  };
  const std::string docXml = readEntry("word/document.xml");
  const std::string numXml = readEntry("word/numbering.xml");
  const std::string fnXml = readEntry("word/footnotes.xml");
  const std::string chartXml = readEntry("word/charts/chart1.xml");
  const std::string relsXml = readEntry("word/_rels/document.xml.rels");
  const std::string ctXml = readEntry("[Content_Types].xml");
  mz_zip_reader_end(&za);
  fs::remove(docxPath, ec);

  CHECK(docXml.find("w:eastAsia=\"FangSong\"") != std::string::npos);
  CHECK(docXml.find("w:eastAsia=\"SimSun\"") != std::string::npos);
  CHECK(docXml.find("w:ascii=\"Times New Roman\"") != std::string::npos);
  CHECK(docXml.find("w:fill=\"1E4E8C\"") != std::string::npos);
  CHECK(docXml.find("<w:tab w:val=\"right\" w:leader=\"dot\"") != std::string::npos);
  CHECK(docXml.find("<w:vertAlign w:val=\"subscript\"/>") != std::string::npos);
  CHECK(docXml.find("<w:vertAlign w:val=\"superscript\"/>") != std::string::npos);
  CHECK(docXml.find("<w:strike/>") != std::string::npos);
  CHECK(docXml.find("w:fill=\"FFF2CC\"") != std::string::npos);
  CHECK(docXml.find("<w:footnoteReference w:id=\"1\"/>") != std::string::npos);
  CHECK(docXml.find("<w:numPr><w:ilvl w:val=\"0\"/><w:numId w:val=\"1\"/></w:numPr>") != std::string::npos);
  CHECK(docXml.find("<w:numPr><w:ilvl w:val=\"1\"/><w:numId w:val=\"2\"/></w:numPr>") != std::string::npos);
  CHECK(numXml.find("<w:numbering") != std::string::npos);
  CHECK(fnXml.find("国家绿色算力能效白皮书") != std::string::npos);
  CHECK(chartXml.find("<c:grouping val=\"stacked\"/>") != std::string::npos);
  CHECK(chartXml.find("<c:overlap val=\"100\"/>") != std::string::npos);
  CHECK(relsXml.find("numbering.xml") != std::string::npos);
  CHECK(relsXml.find("footnotes.xml") != std::string::npos);
  CHECK(ctXml.find("/word/numbering.xml") != std::string::npos);
  CHECK(ctXml.find("/word/footnotes.xml") != std::string::npos);
}

void testGithubDirectHostMatching() {
  CHECK(tr::isGithubDirectHost(L"github.com"));
  CHECK(tr::isGithubDirectHost(L"GitHub.COM"));
  CHECK(tr::isGithubDirectHost(L"api.github.com"));
  CHECK(tr::isGithubDirectHost(L"codeload.github.com"));
  CHECK(tr::isGithubDirectHost(L"release-assets.githubusercontent.com"));
  CHECK(tr::isGithubDirectHost(L"objects.githubusercontent.com"));
  CHECK(tr::isGithubDirectHost(L"raw.githubusercontent.com"));
  CHECK(!tr::isGithubDirectHost(L"evilgithub.com"));
  CHECK(!tr::isGithubDirectHost(L"githubusercontent.com"));
  CHECK(!tr::isGithubDirectHost(L"example.com"));

  CHECK(tr::isGithubDirectUrl(
      L"https://github.com/x500x/Snap2Excel-PP/releases/latest/download/update.json"));
  CHECK(tr::isGithubDirectUrl(L"https://release-assets.githubusercontent.com/abc"));
  CHECK(!tr::isGithubDirectUrl(L"http://github.com/x500x/Snap2Excel-PP"));
  CHECK(!tr::isGithubDirectUrl(L"https://gh-proxy.com/https://github.com/x500x/Snap2Excel-PP"));
}

void testGithubDirectLive() {
  const auto ips = tr::resolveGithubHostIps(L"github.com");
  CHECK(!ips.empty());
  if (!ips.empty()) {
    std::printf("[LIVE] DoH github.com -> %s (%zu IPs)\n", ips[0].c_str(), ips.size());
  }

  tr::DirectRequestOptions opt;
  opt.connectTimeoutMs = 6000;
  opt.ioTimeoutMs = 8000;
  opt.noCache = true;
  tr::DirectResponseHeaders hdrs;
  std::string body;
  std::wstring err;
  const bool ok = tr::githubDirectGetStream(
      L"https://github.com/x500x/Snap2Excel-PP/releases/latest/download/update.json", opt,
      [&](const tr::DirectResponseHeaders& h, std::wstring& /*e*/) {
        hdrs = h;
        return h.status == 200;
      },
      [&](const char* data, size_t len, std::wstring& /*e*/) {
        body.append(data, len);
        return true;
      },
      err);
  CHECK(ok);
  CHECK(hdrs.status == 200);
  CHECK(body.find("\"version\"") != std::string::npos);
  CHECK(body.find("\"sha256\"") != std::string::npos);

  opt.rangeHeader = L"Range: bytes=0-63\r\n";
  tr::DirectResponseHeaders rHdrs;
  std::string rBody;
  std::wstring rErr;
  const bool rok = tr::githubDirectGetStream(
      L"https://github.com/x500x/Snap2Excel-PP/releases/latest/download/update.json", opt,
      [&](const tr::DirectResponseHeaders& h, std::wstring& /*e*/) {
        rHdrs = h;
        return h.status == 206;
      },
      [&](const char* data, size_t len, std::wstring& /*e*/) {
        rBody.append(data, len);
        return true;
      },
      rErr);
  CHECK(rok);
  CHECK(rHdrs.status == 206);
  CHECK(rBody.size() == 64);
  CHECK(!rHdrs.contentRange.empty());
  CHECK(body.size() >= 64 && rBody == body.substr(0, 64));
}

}  // namespace

void testVlmEscalationAndDevicePolicy() {
  // Formatting marks / 1-2 char symbol noise must not be treated as substantive text.
  CHECK(!tr::vlm_policy::isSubstantiveOcrToken(""));
  CHECK(!tr::vlm_policy::isSubstantiveOcrToken("   "));
  CHECK(!tr::vlm_policy::isSubstantiveOcrToken("t"));
  CHECK(!tr::vlm_policy::isSubstantiveOcrToken("It"));
  CHECK(!tr::vlm_policy::isSubstantiveOcrToken("Ht"));
  CHECK(!tr::vlm_policy::isSubstantiveOcrToken("/"));
  CHECK(!tr::vlm_policy::isSubstantiveOcrToken("↓"));
  CHECK(!tr::vlm_policy::isSubstantiveOcrToken("□"));

  // Real Chinese text, multi-digit numbers, and >=3-char codes are substantive.
  CHECK(tr::vlm_policy::isSubstantiveOcrToken("个人所得税自行纳税申报表"));
  CHECK(tr::vlm_policy::isSubstantiveOcrToken("序号"));
  CHECK(tr::vlm_policy::isSubstantiveOcrToken("96"));
  CHECK(tr::vlm_policy::isSubstantiveOcrToken("0.15"));
  CHECK(tr::vlm_policy::isSubstantiveOcrToken("CCS"));
  CHECK(tr::vlm_policy::isSubstantiveOcrToken("AFAE71B"));

  // Defect-free strong-wired form with many empty-cell formatting marks uses substantive conf.
  CHECK(tr::vlm_policy::shouldUseSubstantiveConfidenceForTierA(true, 0.0, 0.98, 165, 48));
  // Broken grid energy or wireless table keeps full-box Tier-A check.
  CHECK(!tr::vlm_policy::shouldUseSubstantiveConfidenceForTierA(false, 0.0, 0.98, 165, 48));
  CHECK(!tr::vlm_policy::shouldUseSubstantiveConfidenceForTierA(true, 24.0, 0.98, 165, 48));
  CHECK(!tr::vlm_policy::shouldUseSubstantiveConfidenceForTierA(true, 0.0, 0.98, 50, 48));

  // Formatting-mark noise filter preserves single digits ('0'..'9') while catching 't'/'It'/'↵'.
  CHECK(tr::vlm_policy::isFormattingMarkNoiseToken("t"));
  CHECK(tr::vlm_policy::isFormattingMarkNoiseToken("It"));
  CHECK(tr::vlm_policy::isFormattingMarkNoiseToken("Ht"));
  CHECK(tr::vlm_policy::isFormattingMarkNoiseToken("\xE2\x86\xB5"));
  CHECK(!tr::vlm_policy::isFormattingMarkNoiseToken("5"));
  CHECK(!tr::vlm_policy::isFormattingMarkNoiseToken("23"));
  CHECK(!tr::vlm_policy::isFormattingMarkNoiseToken("税率"));
  CHECK(tr::vlm_policy::shouldFilterFormattingMarkNoiseForAuto(true, 48, 0.95, 100));
  CHECK(!tr::vlm_policy::shouldFilterFormattingMarkNoiseForAuto(false, 48, 0.95, 100));
  CHECK(!tr::vlm_policy::shouldFilterFormattingMarkNoiseForAuto(true, 48, 0.75, 100));

  // UMA iGPU (128 MiB dedicated aperture) rejected in Auto; >=2 GiB dGPU accepted.
  CHECK(!tr::vlm_policy::shouldUseGpuForVlmAuto(false, 8ULL * 1024 * 1024 * 1024));
  CHECK(!tr::vlm_policy::shouldUseGpuForVlmAuto(true, 128ULL * 1024 * 1024));
  CHECK(tr::vlm_policy::shouldUseGpuForVlmAuto(true, 4ULL * 1024 * 1024 * 1024));

  // Opportunistic Auto VLM RAM guard (2048 MiB threshold).
  CHECK(!tr::vlm_policy::hasEnoughRamForOpportunisticVlm(1200ULL * 1024 * 1024));
  CHECK(tr::vlm_policy::hasEnoughRamForOpportunisticVlm(2500ULL * 1024 * 1024));
}

void testCandidateTournamentAndPdfWiredPreservation() {
  using namespace tr::table_candidates;

  // 1. Periodic closed-grid detection (e.g. 34-col x 51-row monthly Habit Tracker).
  std::vector<int> xs{0, 120, 210};
  for (int d = 1; d <= 32; ++d) xs.push_back(210 + d * 58);
  std::vector<int> ys{0, 65};
  for (int r = 1; r <= 50; ++r) ys.push_back(65 + r * 38);
  const PeriodicGridMetrics pm = analyzeGridPeriodicity(xs, ys);
  CHECK(pm.totalCols == 34);
  CHECK(pm.totalRows == 51);
  CHECK(pm.periodicCols >= 31);
  CHECK(pm.periodicRows >= 49);
  CHECK(pm.isPeriodicGrid());

  const PeriodicGridMetrics nonPm =
      analyzeGridPeriodicity({0, 80, 340, 410, 780}, {0, 40, 190, 240, 520});
  CHECK(!nonPm.isPeriodicGrid());

  // 2. Periodic grid rescue beats collapsed 10x20 neural output despite 40 blank rows.
  CandidateScoreSummary baseNeural;
  baseNeural.rows = 10;
  baseNeural.cols = 20;
  baseNeural.nonEmptyRows = 10;
  baseNeural.nonEmptyCells = 32;
  baseNeural.totalChars = 140;
  baseNeural.ocrTotalChars = 140;
  baseNeural.totalNonEmptyOcr = 48;
  baseNeural.matchedOcrBoxes = 42;
  baseNeural.unmatchedOcrBoxes = 6;
  baseNeural.crossRuleCellMerges = 4;
  baseNeural.spatialOrderViolations = 2;
  baseNeural.interiorBlankRows = 0;
  baseNeural.isPeriodicGrid = false;

  CandidateScoreSummary selfWiredPartial = baseNeural;
  selfWiredPartial.rows = 50;
  selfWiredPartial.cols = 34;
  selfWiredPartial.nonEmptyCells = 41;
  selfWiredPartial.totalChars = 120;  // dropped top unbordered header row
  selfWiredPartial.matchedOcrBoxes = 41;
  selfWiredPartial.unmatchedOcrBoxes = 7;
  selfWiredPartial.crossRuleCellMerges = 0;
  selfWiredPartial.spatialOrderViolations = 0;
  selfWiredPartial.interiorBlankRows = 38;
  selfWiredPartial.isPeriodicGrid = true;

  CandidateScoreSummary fullPeriodicCv = selfWiredPartial;
  fullPeriodicCv.rows = 51;
  fullPeriodicCv.cols = 34;
  fullPeriodicCv.nonEmptyCells = 48;
  fullPeriodicCv.totalChars = 140;
  fullPeriodicCv.matchedOcrBoxes = 48;
  fullPeriodicCv.unmatchedOcrBoxes = 0;
  fullPeriodicCv.crossRuleCellMerges = 0;
  fullPeriodicCv.spatialOrderViolations = 0;
  fullPeriodicCv.interiorBlankRows = 38;
  fullPeriodicCv.isPeriodicGrid = true;

  // Periodic closed grid beats collapsed neural baseline AND beats partial self_wired.
  CHECK(shouldSelectOverCurrentBest(baseNeural, baseNeural, /*currentIsNeural=*/true,
                                    fullPeriodicCv, /*ocrRows=*/15, false, 0));
  CHECK(shouldSelectOverCurrentBest(baseNeural, selfWiredPartial, /*currentIsNeural=*/false,
                                    fullPeriodicCv, /*ocrRows=*/15, false, 0));

  // Periodic candidate that crushes populated cells (< currentBest.nonEmptyCells) must be rejected.
  CandidateScoreSummary crushedPeriodic = fullPeriodicCv;
  crushedPeriodic.nonEmptyCells = 18;
  CHECK(!shouldSelectOverCurrentBest(baseNeural, baseNeural, /*currentIsNeural=*/true,
                                     crushedPeriodic, /*ocrRows=*/15, false, 0));

  // Clean Model-First neural baseline rejects phantom blank-row over-splits on non-periodic tables.
  CandidateScoreSummary cleanNeural = baseNeural;
  cleanNeural.unmatchedOcrBoxes = 0;
  cleanNeural.crossRuleCellMerges = 0;
  cleanNeural.spatialOrderViolations = 0;
  CandidateScoreSummary phantomSplit = cleanNeural;
  phantomSplit.rows = 14;
  phantomSplit.interiorBlankRows = 3;
  phantomSplit.isPeriodicGrid = false;
  CHECK(!shouldSelectOverCurrentBest(cleanNeural, cleanNeural, /*currentIsNeural=*/true,
                                     phantomSplit, /*ocrRows=*/10, false, 0));

  // 3. cleanOcrPageTable preserves blank rows, blank columns, and bottom rowspans on
  //    non-bank wired PDFs while stripping explicit page-number footer noise.
  tr::PdfPageTable tracker;
  tracker.tableCls = "wired_table";
  tracker.grid.assign(9, std::vector<std::string>(8));
  tracker.spans.assign(9, std::vector<tr::CellSpan>(8));
  tracker.grid[0][0] = "Habit Tracker";
  tracker.grid[0][7] = "Month";
  tracker.grid[1][0] = "to do";
  tracker.grid[1][1] = "星期";
  tracker.grid[2][1] = "日期";
  for (int c = 2; c < 7; ++c) tracker.grid[2][(size_t)c] = std::to_string(c - 1);
  tracker.grid[4][0] = "12";
  tracker.spans[4][0].rowspan = 4;
  tracker.spans[4][0].colspan = 1;
  for (int r = 5; r <= 7; ++r) {
    tracker.spans[(size_t)r][0].anchorRow = 4;
    tracker.spans[(size_t)r][0].anchorCol = 0;
  }
  tracker.grid[8][0] = "第1页 共1页";  // trailing page footer noise
  tr::cleanOcrPageTable(&tracker);
  CHECK(tracker.grid.size() == 8);
  CHECK(tracker.grid[0].size() == 8);  // blank column 7 body preserved
  CHECK(tracker.spans.size() == 8);
  CHECK(tracker.spans[4][0].rowspan == 4);  // bottom covered blank rows 5..7 NOT popped
  CHECK(tracker.grid[0][0] == "Habit Tracker");

  // Bank statement PDF still strips leading account noise and empty columns.
  tr::PdfPageTable bank;
  bank.tableCls = "wired_table";
  bank.grid = {
      {"某某银行交易明细", "", "", "", ""},
      {"交易日期", "", "金额", "余额", "摘要"},
      {"2026-01-05", "", "-500.00", "1,234.56", "李建国 (房租)"},
  };
  tr::cleanOcrPageTable(&bank);
  CHECK(bank.grid.size() == 2);
  CHECK(bank.grid[0].size() == 4);
  CHECK(bank.grid[1][3] == "李建国（房租）");
}

void testFinancialThreeLayerAndRules() {
  using namespace tr::fin;

  // REV-03 mandatory edge-case vectors
  auto vZero = parseFinancialCell("00123");
  CHECK(vZero.kind == SemanticKind::Identifier && !vZero.exportAsNumber && vZero.rawText == "00123");

  auto vId18 = parseFinancialCell("11010119900307123X");
  CHECK(vId18.kind == SemanticKind::Identifier && !vId18.exportAsNumber);

  auto vCard16 = parseFinancialCell("6222021001123456");
  CHECK(vCard16.kind == SemanticKind::Identifier && !vCard16.exportAsNumber);

  auto vMobile = parseFinancialCell("13800138000");
  CHECK(vMobile.kind == SemanticKind::Identifier && !vMobile.exportAsNumber);

  auto vNeg = parseFinancialCell("-0.01");
  CHECK(vNeg.okNumeric && vNeg.exportAsNumber && vNeg.hasExactFixed && vNeg.scaledMicros == -10000LL);

  auto vUniNeg = parseFinancialCell("\xE2\x88\x92" "0.01");  // U+2212 minus
  CHECK(vUniNeg.okNumeric && vUniNeg.hasExactFixed && vUniNeg.scaledMicros == -10000LL);

  auto vAcc = parseFinancialCell("(1,234.50)");
  CHECK(vAcc.okNumeric && vAcc.isAccountingNeg && vAcc.hasExactFixed &&
        vAcc.scaledMicros == -1234500000LL && vAcc.exportAsNumber);

  auto vPct = parseFinancialCell("1.20%");
  CHECK(vPct.okNumeric && vPct.isPercent && vPct.exportAsNumber &&
        std::abs(vPct.numericValue - 0.012) < 1e-9);

  auto vCommaOk = parseFinancialCell("1,234");
  CHECK(vCommaOk.okNumeric && vCommaOk.exportAsNumber && vCommaOk.scaledMicros == 1234000000LL);

  // Malformed comma & European decimal MUST stay text (never guess!)
  auto vBadComma = parseFinancialCell("1,234,56");
  CHECK(vBadComma.kind == SemanticKind::Ambiguous && !vBadComma.exportAsNumber);
  auto vEuro = parseFinancialCell("1.234,56");
  CHECK(vEuro.kind == SemanticKind::Ambiguous && !vEuro.exportAsNumber);

  // Ambiguous short date vs valid/invalid leap-year date
  auto vAmbDate = parseFinancialCell("03/04/05");
  CHECK(vAmbDate.kind == SemanticKind::Ambiguous && !vAmbDate.exportAsNumber);
  auto vLeapOk = parseFinancialCell("2024-02-29");
  CHECK(vLeapOk.isDate && vLeapOk.exportAsNumber);
  auto vLeapBad = parseFinancialCell("2023-02-29");
  CHECK(!vLeapBad.isDate && !vLeapBad.exportAsNumber);

  // Placeholder dash distinct from empty and distinct from 0
  auto vDash = parseFinancialCell("\xE2\x80\x94");  // —
  CHECK(vDash.kind == SemanticKind::PlaceholderDash && !vDash.okNumeric && !vDash.exportAsNumber);

  // Chinese 万元 unit preserved (not silently stripped into raw Excel number)
  auto vWan = parseFinancialCell("12.5\xE4\xB8\x87\xE5\x85\x83");  // 12.5万元
  CHECK(vWan.okNumeric && vWan.unitScale == UnitScale::WanYuan && !vWan.exportAsNumber);

  // Force-text override respects user intent
  auto vForced = parseFinancialCell("123.45", /*forceText=*/true);
  CHECK(vForced.okNumeric && !vForced.exportAsNumber && vForced.reason == "explicit_user_text");

  // Exact fixed-point sum: 0.10 + 0.20 == 0.30, intentional 500 mismatch flagged without altering details,
  // and mixed currency/unit rows skipped rather than summed!
  std::vector<std::vector<std::string>> finRows = {
      {"项目", "精确小数", "差500元", "混币种", "混单位"},
      {"A", "0.10", "1,000.00", "¥100.00", "10万元"},
      {"B", "0.20", "2,000.00", "$100.00", "5元"},
      {"合计", "0.30", "3,500.00", "¥200.00", "15万元"},
  };
  auto audits = auditFinancialSums(finRows);
  bool okDec = false, okDiff500 = false, okMixCurr = false, okMixUnit = false;
  for (const auto& a : audits) {
    if (a.row == 3 && a.col == 1) okDec = (a.status == SumCheckStatus::Matched && a.diffMicros == 0);
    if (a.row == 3 && a.col == 2) {
      okDiff500 = (a.status == SumCheckStatus::Mismatch && std::llabs(a.diffMicros - 500000000LL) == 0);
    }
    if (a.row == 3 && a.col == 3) okMixCurr = (a.status == SumCheckStatus::SkippedMixedCurrency && a.formula.empty());
    if (a.row == 3 && a.col == 4) okMixUnit = (a.status == SumCheckStatus::SkippedMixedUnit && a.formula.empty());
  }
  CHECK(okDec && okDiff500 && okMixCurr && okMixUnit);

  // Separate writeSumFormulas toggle: verifySums=true + writeSumFormulas=false must emit ZERO <f> formulas!
  tr::XlsxOptions noFormulaOpt;
  noFormulaOpt.smartTypes = true;
  noFormulaOpt.verifySums = true;
  noFormulaOpt.writeSumFormulas = false;
  const std::string bytesNoF = tr::buildXlsxBytes(finRows, "NoFormula", nullptr, nullptr, noFormulaOpt);
  CHECK(bytesNoF.find("<f>") == std::string::npos);
  CHECK(bytesNoF.find("FFFEE2E2") != std::string::npos);  // mismatch highlight still present

  // User forceTextMask prevents smart numeric conversion even with smartTypes=true
  std::vector<std::vector<bool>> forceMask(4, std::vector<bool>(5, false));
  forceMask[1][1] = true;
  const std::string bytesMask =
      tr::buildXlsxBytes(finRows, "Mask", nullptr, nullptr, noFormulaOpt, nullptr, nullptr, nullptr, &forceMask);
  CHECK(bytesMask.find("t=\"inlineStr\"><is><t xml:space=\"preserve\">0.10</t>") != std::string::npos);

  // REV-04 financial rules: running balance + OCR 0/O confusion + reverse-order safe guard
  std::vector<std::vector<std::string>> stmtRows = {
      {"交易日期", "交易金额", "余额", "身份证号"},
      {"2026-01-01", "100.00", "1,000.00", "110101199001011234"},
      {"2026-01-02", "-200.00", "800.00", "11010119900101123"},  // 17 chars -> length anomaly
      {"2026-01-03", "+500.00", "1,300.00", "110101199001011234"},
      {"2026-01-04", "10O.00", "1,500.00", "110101199001011234"},  // 'O' in numeric col!
      {"2026-01-05", "-100.00", "1,200.00", "110101199001011234"}, // expected 1400, actual 1200!
  };
  auto rw = auditFinancialRules(stmtRows);
  bool sawOcrConf = false, sawIdLen = false, sawBalErr = false;
  for (const auto& w : rw) {
    if (w.kind == RuleWarningKind::OcrDigitConfusion && w.row == 4 && w.col == 1) sawOcrConf = true;
    if (w.kind == RuleWarningKind::IdLengthAnomaly && w.row == 2 && w.col == 3) sawIdLen = true;
    if (w.kind == RuleWarningKind::RunningBalanceMismatch && w.row == 5 && w.col == 2) sawBalErr = true;
  }
  CHECK(sawOcrConf && sawIdLen && sawBalErr);
}

void testProofreadEngineHonestyAndNav() {
  using namespace tr::proofread;

  // Case 1: All unknown confidence (-1.0) and 0 applicable sums -> MUST NOT claim "置信度良好" or "校验通过"
  std::vector<std::vector<std::string>> gUnknown = {{"科目", "金额"}, {"办公费", "100.00"}};
  std::vector<std::vector<float>> cUnknown(2, std::vector<float>(2, -1.0f));
  SheetProofreadInput in1;
  in1.grid = &gUnknown;
  in1.legacyConf = &cUnknown;
  auto rep1 = analyzeSheet(in1);
  CHECK(rep1.totalContentCells == 4 && rep1.scoredCells == 0 && rep1.unscoredCells == 4);
  CHECK(rep1.sumChecksApplicable == 0 && rep1.flagged.empty());
  const std::string sum1 = formatSheetSummaryUtf8(rep1);
  CHECK(sum1.find("未发现已检查项目中的异常") != std::string::npos);
  CHECK(sum1.find("未评估 4 格") != std::string::npos);
  CHECK(sum1.find("未找到可校验合计") != std::string::npos);
  CHECK(sum1.find("所有单元格置信度良好") == std::string::npos);

  // Case 2: Boundary 0.849 vs 0.85 + merged covered slave not double-counted + multi-reason cell counted once
  std::vector<std::vector<std::string>> gMix = {
      {"项目", "金额"},
      {"A", "100.00"},
      {"B", "200.00"},
      {"合计", "350.00"},  // sum mismatch AND low conf 0.70 -> ONE flagged cell with 2 reasons!
  };
  std::vector<std::vector<CellProofreadMeta>> meta(4, std::vector<CellProofreadMeta>(2));
  meta[1][1].modelConf = 0.849f;  // flagged!
  meta[2][1].modelConf = 0.850f;  // NOT flagged!
  meta[3][1].modelConf = 0.700f;  // low conf + sum mismatch -> 1 cell, 2 reasons!
  SheetProofreadInput in2;
  in2.grid = &gMix;
  in2.meta = &meta;
  auto rep2 = analyzeSheet(in2);
  CHECK(rep2.flagged.size() == 2);
  const CellFlagItem* fSum = rep2.flagAt(3, 1);
  CHECK(fSum != nullptr && fSum->reasons.size() == 2 && fSum->hasSumMismatch);

  // Circular F8 / Shift+F8 visits every flagged cell exactly once
  int i0 = findNextFlaggedIndex(rep2, -1, -1, false);
  int i1 = findNextFlaggedIndex(rep2, rep2.flagged[(size_t)i0].row, rep2.flagged[(size_t)i0].col, false);
  int i2 = findNextFlaggedIndex(rep2, rep2.flagged[(size_t)i1].row, rep2.flagged[(size_t)i1].col, false);
  int iRev = findNextFlaggedIndex(rep2, rep2.flagged[(size_t)i0].row, rep2.flagged[(size_t)i0].col, true);
  CHECK(i0 == 0 && i1 == 1 && i2 == 0 && iRev == 1);

  // Anonymized exception CSV must NOT leak raw text "合计" or raw monetary value "350.00"
  auto wbRep = analyzeWorkbook({in2});
  const std::string csv = exportAnonymizedExceptionCsv(wbRep, "anon_doc_01", 7);
  CHECK(csv.find("anon_doc_01,7,1,B4") != std::string::npos);
  CHECK(csv.find("sum_mismatch") != std::string::npos);
  CHECK(csv.find("合计") == std::string::npos);
  CHECK(csv.find("350.00") == std::string::npos);
}

void testWorkspaceHistoryAndStructuralMapping() {
  using namespace tr::workspace;

  DocumentSession doc;
  const uint64_t gen1 = doc.beginNewDocument("test.png", "fp123", false, false);
  CHECK(doc.isTaskCurrent(doc.documentId, gen1));

  // Build 3 sheets to verify multi-sheet isolation
  doc.sheets.resize(3);
  for (int s = 0; s < 3; ++s) {
    TableState ts;
    ts.sheetName = "S" + std::to_string(s + 1);
    ts.grid = {{"Item", "Val"}, {"A", "100"}, {"B", "200"}, {"Total", "300"}};
    std::vector<std::vector<float>> conf(4, std::vector<float>(2, 0.96f));
    conf[1][1] = 0.65f;  // low conf on (1,1)
    std::vector<std::vector<tr::CellNormRect>> boxes(4, std::vector<tr::CellNormRect>(2));
    boxes[1][1] = {0.5f, 0.25f, 0.9f, 0.5f};
    ts.initMetaFromRecognition(conf, boxes, s, 0);
    doc.sheets[(size_t)s].resetFromRecognition(ts);
  }
  doc.markSaved();
  CHECK(!doc.hasUnsavedWork());

  // Edit low-conf cell on sheet 0: modelConf MUST remain 0.65f (never faked to 1.0!)
  auto& s0 = doc.sheets[0];
  CHECK(s0.editCell(1, 1, "150"));
  CHECK(doc.hasUnsavedWork());
  CHECK(std::fabs(s0.current.meta[1][1].modelConf - 0.65f) < 1e-4f);
  CHECK(s0.current.meta[1][1].userEdited && !s0.current.meta[1][1].userVerified);
  // Sheet 1 & 2 completely untouched
  CHECK(!doc.sheets[1].isModifiedFromOriginal() && !doc.sheets[2].isModifiedFromOriginal());

  // Explicitly verify, then edit again -> old verification MUST be invalidated!
  CHECK(s0.verifyCell(1, 1));
  CHECK(s0.current.meta[1][1].isVerificationValidFor("150"));
  CHECK(s0.editCell(1, 1, "160"));
  CHECK(!s0.current.meta[1][1].isVerificationValidFor("160"));

  // Undo & redo preserve metadata cleanly
  CHECK(s0.undo());
  CHECK(s0.current.grid[1][1] == "150" && s0.current.meta[1][1].isVerificationValidFor("150"));
  CHECK(s0.redo());
  CHECK(s0.current.grid[1][1] == "160" && !s0.current.meta[1][1].isVerificationValidFor("160"));

  // Insert row at index 1: (1,1) shifts to (2,1), new row (1,1) has unknown conf (-1.0f)!
  CHECK(s0.insertRows(1, 1));
  CHECK(s0.current.rows() == 5);
  CHECK(s0.current.meta[1][1].modelConf < 0.0f);
  CHECK(std::fabs(s0.current.meta[2][1].modelConf - 0.65f) < 1e-4f);
  CHECK(s0.current.meta[2][1].origin.hasExactBox);

  // Insert col at index 0: (2,1) shifts to (2,2), new col 0 is unknown (-1.0f)
  CHECK(s0.insertCols(0, 1));
  CHECK(s0.current.cols() == 3);
  CHECK(s0.current.meta[2][0].modelConf < 0.0f);
  CHECK(std::fabs(s0.current.meta[2][2].modelConf - 0.65f) < 1e-4f);

  // Undo both structural edits -> exact restoration!
  CHECK(s0.undo() && s0.undo());
  CHECK(s0.current.rows() == 4 && s0.current.cols() == 2);
  CHECK(std::fabs(s0.current.meta[1][1].modelConf - 0.65f) < 1e-4f);

  // Stale background task generation rejected
  const uint64_t gen2 = doc.nextTaskGeneration();
  CHECK(!doc.isTaskCurrent(doc.documentId, gen1));
  CHECK(doc.isTaskCurrent(doc.documentId, gen2));
}

void testWorkspacePersistenceAndRecovery() {
  using namespace tr::workspace;
  using namespace tr::workspace_io;

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "snap2excel_ut_ws";
  std::filesystem::create_directories(tmpDir);
  const std::string srcFile = (tmpDir / "src.txt").string();
  {
    std::ofstream f(srcFile, std::ios::binary);
    f << "source-image-bytes-v1";
  }

  DocumentSession doc;
  doc.beginNewDocument(srcFile, computeSourceFingerprint(srcFile), /*sensitive=*/false, false);
  doc.sheets.resize(1);
  TableState ts;
  ts.sheetName = "Sheet1";
  ts.grid = {{"A", "B"}, {"1", "2"}};
  ts.initMetaFromRecognition({{0.9f, 0.7f}, {0.95f, 0.6f}},
                             {{{0, 0, 0.5f, 0.5f}, {0.5f, 0, 1, 0.5f}},
                              {{0, 0.5f, 0.5f, 1}, {0.5f, 0.5f, 1, 1}}}, 0, 0);
  doc.sheets[0].resetFromRecognition(ts);
  doc.sheets[0].editCell(1, 1, "200");
  doc.sheets[0].verifyCell(1, 1);

  DraftPolicy pol;
  const std::string wsPath = (tmpDir / "session_1.s2ew").string();
  std::wstring err;
  CHECK(saveWorkspaceFile(wsPath, doc, pol, "1.3.4", "sess-1", &err));

  // Save a second generation so `.bak` exists with v1
  doc.sheets[0].editCell(1, 0, "100");
  CHECK(saveWorkspaceFile(wsPath, doc, pol, "1.3.4", "sess-1", &err));

  auto loaded = loadWorkspaceWithBackupFallback(wsPath);
  CHECK(loaded.status == LoadStatus::Ok && loaded.sourceExists && loaded.sourceFingerprintMatched);
  CHECK(loaded.session.sheets.size() == 1 && loaded.session.sheets[0].current.grid[1][0] == "100");
  CHECK(loaded.session.sheets[0].current.meta[1][1].isVerificationValidFor("200"));
  CHECK(loaded.session.sheets[0].current.meta[1][1].origin.hasExactBox);

  // Corrupt primary draft -> must automatically recover previous generation from `.bak`!
  {
    std::ofstream corrupt(wsPath, std::ios::binary | std::ios::trunc);
    corrupt << "CORRUPTED_MID_CRASH";
  }
  auto recovered = loadWorkspaceWithBackupFallback(wsPath);
  CHECK(recovered.status == LoadStatus::OkFromBackup);
  CHECK(recovered.session.sheets[0].current.grid[1][1] == "200");

  // Sensitive document blocked from auto-saving on disk!
  DocumentSession sens = doc;
  sens.isSensitive = true;
  const std::string sensPath = (tmpDir / "sensitive.s2ew").string();
  std::filesystem::remove(sensPath);
  CHECK(!saveWorkspaceFile(sensPath, sens, pol, "1.3.4", "sess-2", &err, /*isExplicitUserSave=*/false));
  CHECK(!std::filesystem::exists(sensPath));

  // Unknown newer schema version rejected & never overwritten!
  WorkspaceFileMeta futureMeta;
  futureMeta.schemaVersion = 99u;
  const std::string futureBytes = serializeWorkspaceBytes(doc, futureMeta);
  const std::string futurePath = (tmpDir / "future_v99.s2ew").string();
  {
    std::ofstream f(futurePath, std::ios::binary | std::ios::trunc);
    f.write(futureBytes.data(), static_cast<std::streamsize>(futureBytes.size()));
  }
  auto futRes = loadWorkspaceWithBackupFallback(futurePath);
  CHECK(futRes.status == LoadStatus::NewerSchemaUnsupported);
  CHECK(!saveWorkspaceFile(futurePath, doc, pol, "1.3.4", "sess-1", &err, /*isExplicitUserSave=*/true));

  // Source modification disables ungrounded bbox overlay on recovery
  {
    std::ofstream f(srcFile, std::ios::binary | std::ios::trunc);
    f << "MODIFIED_SOURCE_FILE_CONTENT";
  }
  auto afterMod = loadWorkspaceWithBackupFallback(wsPath);
  CHECK(afterMod.status == LoadStatus::OkFromBackup && afterMod.sourceExists &&
        !afterMod.sourceFingerprintMatched);
  CHECK(!afterMod.session.sheets[0].current.meta[1][1].origin.hasExactBox);
}

void testAtomicExportAndBatchIdempotency() {
  using namespace tr::atomic_io;
  using namespace tr::batch;

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "snap2excel_ut_io";
  std::filesystem::create_directories(tmpDir);

  // OUT-01: Pre-existing target file MUST remain untouched when export fails validation
  const std::string targetXlsx = (tmpDir / "protected.xlsx").string();
  const std::string sentinel = "EXISTING_GOOD_WORKBOOK_SENTINEL_BYTES";
  {
    std::ofstream f(targetXlsx, std::ios::binary | std::ios::trunc);
    f.write(sentinel.data(), static_cast<std::streamsize>(sentinel.size()));
  }
  std::wstring err;
  const std::string badZip = "NOT_A_VALID_ZIP_PAYLOAD_AT_ALL_012345678901234567890123456789012345";
  CHECK(!writeFileBytesAtomic(targetXlsx, badZip.data(), badZip.size(), {"[Content_Types].xml"}, &err));
  std::string afterFail;
  CHECK(tr::readFileBytes(targetXlsx, afterFail) && afterFail == sentinel);

  // Excel cell limit check rejects >32767 char cell cleanly without silent truncation
  std::vector<std::vector<std::string>> hugeCell = {{std::string(40000, 'X')}};
  std::string capErr;
  CHECK(!checkExcelGridLimits(hugeCell, capErr) && !capErr.empty());

  // SAVE-03: Batch queue collision, recursive guard, idempotent resume, user-edit protection, WPS no-replay
  BatchQueue q;
  q.batchId = "b-001";
  q.outputDir = (tmpDir / "out").string();
  std::filesystem::create_directories(q.outputDir);

  BatchItem it1;
  it1.inputPath = (tmpDir / "folderA" / "report.png").string();
  it1.sourceFingerprint = "fpA";
  it1.configKey = "auto";
  BatchItem it2;
  it2.inputPath = (tmpDir / "folderB" / "report.png").string();  // duplicate stem!
  it2.sourceFingerprint = "fpB";
  it2.configKey = "auto";
  BatchItem it3;
  it3.inputPath = (tmpDir / "out" / "recursive.png").string();  // inside outputDir!
  it3.sourceFingerprint = "fpC";
  it3.configKey = "auto";
  BatchItem it4;
  it4.inputPath = (tmpDir / "folderA" / "wps_job.png").string();
  it4.sourceFingerprint = "fpD";
  it4.hasExternalSideEffect = true;
  it4.state = ItemState::Running;  // interrupted mid-WPS write!

  q.items = {it1, it2, it3, it4};
  q.resolveOutputCollisions(".xlsx");
  CHECK(q.items[0].outputPath != q.items[1].outputPath);
  CHECK(q.items[1].outputPath.find("report-2.xlsx") != std::string::npos);
  CHECK(q.items[2].state == ItemState::Skipped);

  // Commit item 0, verify idempotent skip on resume, then simulate user edit -> protected!
  {
    std::ofstream f(q.items[0].outputPath, std::ios::binary | std::ios::trunc);
    f << "COMMITTED_OUTPUT_V1";
  }
  q.markCommitted(q.items[0]);
  CHECK(!q.shouldRunOnResume(q.items[0]));  // already committed & intact -> skip
  {
    std::ofstream f(q.items[0].outputPath, std::ios::binary | std::ios::trunc);
    f << "USER_MANUALLY_EDITED_EXCEL_CONTENT";
  }
  CHECK(!q.shouldRunOnResume(q.items[0]));  // user edited -> NEVER overwrite!
  CHECK(q.items[0].state == ItemState::NeedsUser &&
        q.items[0].failureClass == FailureClass::UserModifiedTarget);

  // Interrupted WPS item MUST NOT auto-replay!
  CHECK(!q.shouldRunOnResume(q.items[3]));
  CHECK(q.items[3].state == ItemState::NeedsUser &&
        q.items[3].failureClass == FailureClass::ExternalSideEffectAmbiguous);

  // Checkpoint save/load round-trip
  const std::string ckptPath = (tmpDir / "batch.ckpt").string();
  CHECK(q.saveCheckpoint(ckptPath, &err));
  BatchQueue qLoaded;
  CHECK(qLoaded.loadCheckpoint(ckptPath) && qLoaded.items.size() == 4);
  CHECK(qLoaded.items[1].outputPath == q.items[1].outputPath);
}

void testPdfMergeNonContiguousAndAccountGuard() {
  using namespace tr;
  // 1. Non-contiguous pages (1-3, 5) MUST NOT auto-merge across the gap (page 4 skipped).
  PdfPageTable p1;
  p1.pageStart = 1;
  p1.pageEnd = 3;
  p1.grid = {{"交易日期", "摘要", "金额"}, {"2026-01-01", "工资", "10000.00"}};
  PdfPageTable p5;
  p5.pageStart = 5;
  p5.pageEnd = 5;
  p5.grid = {{"交易日期", "摘要", "金额"}, {"2026-01-20", "房租", "-3000.00"}};
  auto nonContig = mergePdfPageTables({p1, p5}, /*stripPageNoise=*/true);
  CHECK(nonContig.size() == 2);
  CHECK(nonContig[0].pageStart == 1 && nonContig[0].pageEnd == 3);
  CHECK(nonContig[1].pageStart == 5 && nonContig[1].pageEnd == 5);

  // 2. Consecutive pages with conflicting explicit account metadata MUST stay separate!
  PdfPageTable acctA;
  acctA.pageStart = 1;
  acctA.pageEnd = 1;
  acctA.grid = {{"账号：6222021234560001", "", ""},
                {"交易日期", "摘要", "金额"},
                {"2026-01-01", "入账", "500.00"}};
  PdfPageTable acctB;
  acctB.pageStart = 2;
  acctB.pageEnd = 2;
  acctB.grid = {{"账号：6222029999998888", "", ""},
                {"交易日期", "摘要", "金额"},
                {"2026-01-02", "出账", "-100.00"}};
  auto diffAccts = mergePdfPageTables({acctA, acctB}, /*stripPageNoise=*/true);
  CHECK(diffAccts.size() == 2);

  // 3. Consecutive pages of the SAME statement/account still merge cleanly & dedupe header.
  PdfPageTable acctA2;
  acctA2.pageStart = 2;
  acctA2.pageEnd = 2;
  acctA2.grid = {{"交易日期", "摘要", "金额"}, {"2026-01-03", "消费", "-50.00"}};
  auto sameAcct = mergePdfPageTables({acctA, acctA2}, /*stripPageNoise=*/true);
  CHECK(sameAcct.size() == 1);
  CHECK(sameAcct[0].grid.size() == 4);
  CHECK(sameAcct[0].pageStart == 1 && sameAcct[0].pageEnd == 2);
}

int main(int argc, char** argv) {
  testOoxmlSanitizeAndZip();
  testVlmEscalationAndDevicePolicy();
  testCandidateTournamentAndPdfWiredPreservation();
  testBinaryDeltaPatcher();
  testYamlLiteParser();
  testSmartNumberParsing();
  testCommercialXlsxStyleAndSumAudit();
  testFinancialThreeLayerAndRules();
  testProofreadEngineHonestyAndNav();
  testWorkspaceHistoryAndStructuralMapping();
  testWorkspacePersistenceAndRecovery();
  testAtomicExportAndBatchIdempotency();
  testPdfMergeNonContiguousAndAccountGuard();
  testXlsxGenerationAndSheetNames();
  testMarkdownAndTextExport();
  testDocxTableAndChartOoxml();
  testDocxLayoutAndSectionSwitching();
  testDocxOmmlFormulaOoxml();
  testDocxScannedRichFeaturesOoxml();
  testDocxCommercialTypographyAndFootnotesOoxml();
  testGithubDirectHostMatching();
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--live-github") {
      testGithubDirectLive();
    }
  }
  std::printf("Unit tests complete: %d passed, %d failed\n", gPassed, gFailed);
  return gFailed == 0 ? 0 : 1;
}
