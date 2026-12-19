import glob,sys,os
# frames/*.ppm -> one contact sheet with LED-style pixels.  Usage: sheet.py <frames dir> <out.png>
from PIL import Image, ImageDraw
files=sorted(glob.glob(os.path.join(sys.argv[1] if len(sys.argv)>1 else 'frames','*.ppm')))
S=4
tiles=[]
for f in files:
    im=Image.open(f).convert('RGB'); w,h=im.size
    big=Image.new('RGB',(w*S,h*S),(12,12,12)); d=ImageDraw.Draw(big)
    px=im.load()
    for y in range(h):
        for x in range(w):
            c=px[x,y]
            d.rectangle([x*S,y*S,x*S+S-2,y*S+S-2],fill=c if c!=(0,0,0) else (22,22,22))
    tiles.append((f.split('/')[-1][:-4],big))
W=max(t[1].size[0] for t in tiles)+20
H=sum(t[1].size[1]+22 for t in tiles)+10
sheet=Image.new('RGB',(W,H),(40,40,40)); d=ImageDraw.Draw(sheet); y=5
for n,t in tiles:
    d.text((10,y),n,fill=(220,220,220)); y+=14
    sheet.paste(t,(10,y)); y+=t.size[1]+8
sheet.save(sys.argv[2] if len(sys.argv)>2 else 'sheet.png')
print(len(tiles))
