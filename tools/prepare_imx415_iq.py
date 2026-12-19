#!/usr/bin/env python3
"""为 IMX415 ISP21 IQ 文件补充 1080p LSC，保留原有 4K 配置。"""

import argparse
import copy
import json
from pathlib import Path


SOURCE_RESOLUTION = "3840x2160"
TARGET_RESOLUTION = "1920x1080"
CHANNELS = (
    "lsc_samples_red",
    "lsc_samples_greenR",
    "lsc_samples_greenB",
    "lsc_samples_blue",
)


def adapt_lsc(lsc):
    common = lsc["common"]
    resolutions = common["resolutionAll"]
    table_config = lsc["tbl"]
    tables = table_config["tableAll"]
    if common["resolutionAll_len"] != len(resolutions):
        raise ValueError("resolutionAll_len 与实际条目数不一致")
    if table_config["tableAll_len"] != len(tables):
        raise ValueError("tableAll_len 与实际条目数不一致")
    if any(item["name"] == TARGET_RESOLUTION for item in resolutions):
        raise ValueError("已存在 1080p 网格，请先检查现有配置")
    source_grids = [item for item in resolutions if item["name"] == SOURCE_RESOLUTION]
    if len(source_grids) != 1:
        raise ValueError("需要且只能有一份 3840x2160 网格")
    source_grid = source_grids[0]
    if source_grid["lsc_sect_size_x"] != [240] * 8 or source_grid["lsc_sect_size_y"] != [135] * 8:
        raise ValueError("4K 网格与本项目参考配置不同，需单独分析")
    if len({item["name"] for item in tables}) != len(tables):
        raise ValueError("校正表名称重复")
    if any(item["resolution"] == TARGET_RESOLUTION or
           item["name"].startswith(TARGET_RESOLUTION + "_") for item in tables):
        raise ValueError("已存在 1080p 校正表，请先检查现有配置")

    source_tables = [item for item in tables if item["resolution"] == SOURCE_RESOLUTION]
    if not source_tables:
        raise ValueError("没有可复用的 4K 校正表")
    for table in source_tables:
        if not table["name"].startswith(SOURCE_RESOLUTION + "_"):
            raise ValueError("4K 校正表名称与分辨率不匹配")
        for channel in CHANNELS:
            values = table[channel]["uCoeff"]
            if len(values) != 289 or any(type(value) is not int or not 0 <= value <= 65535
                                         for value in values):
                raise ValueError("校正系数必须是 17×17 的无符号 16 位整数")

    source_names = {item["name"] for item in source_tables}
    for light in lsc["alscCoef"]["illAll"]:
        for reference in light["tableUsed"]:
            if SOURCE_RESOLUTION + "_" + reference["name"] not in source_names:
                raise ValueError("光源引用的 4K 校正表缺失")

    # ISP21 的八段网格覆盖半幅尺寸，纵向累计为 540。
    target_grid = copy.deepcopy(source_grid)
    target_grid.update(
        name=TARGET_RESOLUTION,
        lsc_sect_size_x=[120] * 8,
        lsc_sect_size_y=[67, 68] * 4,
    )
    resolutions.append(target_grid)
    for source in source_tables:
        target = copy.deepcopy(source)
        target["name"] = TARGET_RESOLUTION + source["name"][len(SOURCE_RESOLUTION):]
        target["resolution"] = TARGET_RESOLUTION
        # 初版沿用同一镜头的 4K 增益表，未进行 Binning 重新标定。
        tables.append(target)
    common["resolutionAll_len"] = len(resolutions)
    table_config["tableAll_len"] = len(tables)
    common["enable"] = 1
    return len(source_tables)


def prepare_iq(document):
    result = copy.deepcopy(document)
    summary = []
    for main_scene in result["main_scene"]:
        for sub_scene in main_scene["sub_scene"]:
            isp = sub_scene.get("scene_isp21", {})
            if "lsc_v2" in isp:
                count = adapt_lsc(isp["lsc_v2"])
                summary.append((main_scene["name"], sub_scene["name"], count))
    if not summary:
        raise ValueError("未找到 ISP21 lsc_v2 配置")
    return result, summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="从板端取回的 IQ JSON")
    parser.add_argument("output", type=Path, help="独立的输出 JSON，不覆盖已有文件")
    args = parser.parse_args()
    if args.source.resolve() == args.output.resolve():
        parser.error("输入和输出必须是不同文件")
    try:
        document = json.loads(args.source.read_text(encoding="utf-8"))
        result, summary = prepare_iq(document)
        # 独占创建，保留原文件及已有候选文件。
        with args.output.open("x", encoding="utf-8") as output:
            json.dump(result, output, ensure_ascii=False, indent=2, allow_nan=False)
            output.write("\n")
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"生成失败：{error}\n")
    for main_scene, sub_scene, count in summary:
        print(f"{main_scene}/{sub_scene}：保留 4K，新增 1080p 校正表 {count} 张，启用 LSC")
    print(f"输出：{args.output}")
    print("1080p 系数沿用 4K 数据，尚待实板画质验证。")


if __name__ == "__main__":
    main()
