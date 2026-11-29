"""Match the English Ocarina title menu against an external verified screenshot.

Only the fixed logo and Options label count. The movie animates, and a save
adds Continue above the label. No game image is stored in the checkout.
"""


def layout(path):
    try:
        from PIL import Image
    except ImportError as error:
        raise ValueError('--title-reference needs Pillow in the checkpoint runner environment') from error
    with Image.open(path) as image:
        if image.width * 9 != image.height * 16:
            raise ValueError(f'{path}: title comparison requires the full 16:9 scanout')
        small = image.resize((640, 360), Image.Resampling.BICUBIC).convert('RGB')
    logo = rows(small.crop((186, 101, 464, 211)), gold=True)
    labels = rows(small.crop((259, 234, 381, 350)), gold=False)
    return logo, labels


def rows(image, *, gold):
    rgb = image.load()
    result = []
    for y in range(image.height):
        bits = 0
        for x in range(image.width):
            r, g, b = rgb[x, y]
            if gold:
                on = r > 145 and g > 105 and r - b > 55
            else:
                on = min(r, g, b) > 130 and max(r, g, b) - min(r, g, b) < 55
            bits = (bits << 1) | on
        result.append(bits)
    return result


def agreement(expected, observed):
    # Dice overlap penalizes both missing text and a uniformly bright frame.
    common = sum((a & b).bit_count() for a, b in zip(expected, observed))
    size = sum(a.bit_count() + b.bit_count() for a, b in zip(expected, observed))
    return 2 * common / size if size else 0.


class TitleMenu:
    def __init__(self, reference):
        self.logo, labels = layout(reference)
        # The verified empty-save reference shows Options at y=300..307.
        self.options = labels[300 - 234:308 - 234]
        if sum(r.bit_count() for r in self.logo) < 1000 or sum(r.bit_count() for r in self.options) < 70:
            raise ValueError('reference lacks the Ocarina logo or Options label at the expected position')

    def inspect(self, path):
        logo, labels = layout(path)
        logo_score = agreement(self.logo, logo)
        text_score = max(agreement(self.options, labels[i:i + len(self.options)])
                         for i in range(len(labels) - len(self.options) + 1))
        return {'logo': round(logo_score, 3), 'options': round(text_score, 3),
                'matched': logo_score >= .78 and text_score >= .6}
