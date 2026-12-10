package vendor.cezanne.ai;

/** What portrait() found. */
@VintfStability
parcelable PortraitResult {
    /** share of the picture taken as the subject; 0: none, the output is the input */
    float subject;
    /** whether the depth network shaped the blur */
    boolean depth;
}
