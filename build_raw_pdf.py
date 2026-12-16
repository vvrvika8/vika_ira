#!/usr/bin/env python3
"""Сборка PDF из Markdown через Pandoc и ReportLab (резервный вариант без XeLaTeX)."""
import subprocess
from pathlib import Path
from xml.sax.saxutils import escape
from lxml import html
from reportlab.pdfgen import canvas
from reportlab.platypus import SimpleDocTemplate, Paragraph, Spacer, PageBreak, Table, TableStyle, Preformatted, KeepTogether
from reportlab.lib.styles import ParagraphStyle
from reportlab.lib import colors
from reportlab.lib.enums import TA_CENTER
from reportlab.lib.pagesizes import A4
from reportlab.pdfbase import pdfmetrics
from reportlab.pdfbase.ttfonts import TTFont
from reportlab.lib.units import mm
import os
import sys
import textwrap

base = Path(__file__).resolve().parent
source = Path(sys.argv[1]).resolve() if len(sys.argv)>1 else base / "PMI_RAW.md"
target = source.with_suffix(".pdf")
fonts = [
    Path("/usr/share/fonts/truetype/liberation"),
    Path("/usr/share/fonts/truetype/liberation2"),
    Path(os.environ.get("WINDIR", "C:/Windows")) / "Fonts",
]
font_dir = next((p for p in fonts if (p / "LiberationSerif-Regular.ttf").exists() or (p / "times.ttf").exists()), None)
if font_dir is None:
    sys.exit("Install Liberation Serif or Times New Roman.")
if (font_dir / "LiberationSerif-Regular.ttf").exists():
    regular, bold, italic = "LiberationSerif-Regular.ttf", "LiberationSerif-Bold.ttf", "LiberationSerif-Italic.ttf"
else:
    regular, bold, italic = "times.ttf", "timesbd.ttf", "timesi.ttf"
for name, f in [("Serif", regular), ("Serif-Bold", bold), ("Serif-Italic", italic)]:
    pdfmetrics.registerFont(TTFont(name, str(font_dir / f)))
mono = next((p for p in [Path("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"), Path(os.environ.get("WINDIR", "C:/Windows"))/"Fonts"/"consola.ttf"] if p.exists()), None)
if mono:
    pdfmetrics.registerFont(TTFont("CodeMono", str(mono)))
pdfmetrics.registerFontFamily("Serif", normal="Serif", bold="Serif-Bold", italic="Serif-Italic", boldItalic="Serif-Bold")

raw = subprocess.check_output(["pandoc", str(source), "-t", "html", "--no-highlight"])
root = html.fragment_fromstring(raw.decode(), create_parent=True)
body = ParagraphStyle("body", fontName="Serif", fontSize=11, leading=13.4, spaceAfter=5)
head = ParagraphStyle("h1", parent=body, fontName="Serif-Bold", fontSize=16, leading=19, spaceBefore=10, spaceAfter=6, keepWithNext=True)
sub = ParagraphStyle("h2", parent=head, fontSize=13.5, leading=16, spaceBefore=8)
small = ParagraphStyle("cell", parent=body, fontSize=9.8, leading=11.1, spaceAfter=0)
cellhead = ParagraphStyle("cellhead", parent=small, fontName="Serif-Bold")
code = ParagraphStyle("code", parent=body, fontName="CodeMono" if mono else "Serif", fontSize=8, leading=11, leftIndent=6, spaceBefore=3, spaceAfter=5, backColor=colors.HexColor("#F0F0F0"))
center = ParagraphStyle("center", parent=body, alignment=TA_CENTER, leading=15)
title = ParagraphStyle("title", parent=center, fontName="Serif-Bold", fontSize=18, leading=22)
authors = ParagraphStyle("authors", parent=body, leftIndent=240, leading=17, fontSize=12)
items=[]
width=A4[0]-38*mm

def para(t, st=body):
    return Paragraph(escape(t).replace("\n","<br/>"),st)

def convert(node):
    tag=node.tag
    if tag=="div":
        cl=node.get("class","")
        if cl=="pagebreak":
            items.append(PageBreak())
        elif cl=="cover":
            items.append(Spacer(1, 9*mm))
            for c in node:
                cls=c.get("class","")
                if c.tag=="p": items.append(para(c.text_content(),center))
                elif cls=="cover-title":
                    items.append(Spacer(1,45*mm))
                    for j,p in enumerate(c): items.append(para(p.text_content(),title if j==0 else center))
                elif cls=="authors":
                    items.append(Spacer(1,32*mm))
                    for p in c: items.append(para(p.text_content(),authors))
                elif cls=="city":
                    items.append(Spacer(1,50*mm))
                    for p in c: items.append(para(p.text_content(), center))
        else:
            for c in node: convert(c)
    elif tag in ("h1","h2","h3"):
        heading=node.text_content()
        if source.name=="PMI_RAW.md" and (heading.startswith("5. Средства") or heading.startswith("6. Методы")):
            items.append(PageBreak())
        items.append(para(heading,head if tag=="h1" else sub))
    elif tag=="p":
        items.append(para(node.text_content().strip().replace("\n"," "),body))
    elif tag in ("ul","ol"):
        for i,li in enumerate(node):
            items.append(para(("- " if tag=="ul" else str(i+int(node.get("start","1")))+". ")+li.text_content().strip().replace("\n"," "),body))
    elif tag=="pre":
        content=node.text_content().strip("\n")
        # Preserve command lines, Python indentation and literal characters.
        items.append(KeepTogether([Preformatted(content,code)]))
    elif tag=="table":
        rows=[]
        for i,tr in enumerate(node.xpath(".//tr")):
            rows.append([para(td.text_content().strip().replace("\n"," "),cellhead if i==0 else small) for td in tr.xpath("./th|./td")])
        n=len(rows[0])
        fracs={2:[.37,.63],3:[.15,.38,.47],7:[.15,.16,.14,.14,.14,.14,.13],9:[.07,.16,.15,.10,.10,.12,.09,.09,.12]}.get(n,[1/n]*n)
        t=Table(rows,colWidths=[x*width for x in fracs],repeatRows=1,hAlign="LEFT")
        t.setStyle(TableStyle([("GRID",(0,0),(-1,-1),.5,colors.HexColor("#555555")),("BACKGROUND",(0,0),(-1,0),colors.HexColor("#EEEEEE")),("VALIGN",(0,0),(-1,-1),"TOP"),("LEFTPADDING",(0,0),(-1,-1),5),("RIGHTPADDING",(0,0),(-1,-1),5),("TOPPADDING",(0,0),(-1,-1),4),("BOTTOMPADDING",(0,0),(-1,-1),4)]))
        items.extend([Spacer(1,4),t,Spacer(1,5)])
    else:
        for c in node: convert(c)

if source.name == "PMI_RAW.md":
    items.extend([para("ПРОГРАММА И МЕТОДИКА ИСПЫТАНИЙ",title),para("SOD Raw Ethernet",title),para("МАИ, кафедра 307. Утюж И. А., Панченко В. С.",center),para("Москва, 2026",center),Spacer(1,10)])
for child in root: convert(child)
def footer(c,doc):
    if doc.page>=1:
        c.setFont("Serif",10)
        c.drawCentredString(A4[0]/2,10*mm,str(doc.page))

doc=SimpleDocTemplate(str(target),pagesize=A4,leftMargin=23*mm,rightMargin=15*mm,topMargin=16*mm,bottomMargin=17*mm,title="Программа и методика испытаний SOD Raw Ethernet",author="Утюж И. А., Панченко В. С.")
doc.build(items,onFirstPage=footer,onLaterPages=footer)
print(target)
