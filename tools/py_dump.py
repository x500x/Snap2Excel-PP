"""Dump the Python reference pipeline's intermediate results for a given image.

Useful for debugging parity: writes OCR boxes/texts, cell boxes and the final pred_html as JSON.

Usage:
    python tools/py_dump.py <image> [--out out/py_dump.json]
"""
import argparse
import json
import os

os.environ.setdefault("PADDLE_PDX_MODEL_SOURCE", "BOS")

import numpy as np
from paddleocr import TableRecognitionPipelineV2

M = "SLANet_plus"
D = os.environ.get("SLANET_PLUS_MODEL_DIR", os.path.join("models", M))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--out", default=os.path.join("out", "py_dump.json"))
    args = ap.parse_args()

    pipeline = TableRecognitionPipelineV2(
        use_layout_detection=False,
        use_doc_orientation_classify=False,
        use_doc_unwarping=False,
        enable_mkldnn=False,
        wired_table_structure_recognition_model_name=M,
        wired_table_structure_recognition_model_dir=D,
        wireless_table_structure_recognition_model_name=M,
        wireless_table_structure_recognition_model_dir=D,
        text_detection_model_name="PP-OCRv6_medium_det",
        text_recognition_model_name="PP-OCRv6_small_rec",
    )
    r = pipeline.predict(args.image)[0]
    ocr = r["overall_ocr_res"]
    tr = r["table_res_list"][0]
    out = {
        "rec_boxes": np.asarray(ocr["rec_boxes"]).tolist(),
        "rec_texts": list(ocr["rec_texts"]),
        "rec_scores": [float(x) for x in ocr["rec_scores"]],
        "rec_polys": [np.asarray(p).tolist() for p in ocr["rec_polys"]],
        "dt_polys_all": [np.asarray(p).tolist() for p in ocr["dt_polys"]],
        "pred_html": tr["pred_html"],
        "cell_box_list": np.asarray(tr["cell_box_list"]).tolist(),
        "table_ocr_pred": {
            "rec_boxes": np.asarray(tr["table_ocr_pred"]["rec_boxes"]).tolist(),
            "rec_texts": list(tr["table_ocr_pred"]["rec_texts"]),
        },
    }
    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    json.dump(out, open(args.out, "w", encoding="utf-8"), ensure_ascii=False, indent=1)
    print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
