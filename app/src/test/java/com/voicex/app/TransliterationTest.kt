package com.voicex.app

import com.voicex.app.output.Transliteration
import org.junit.Assert.assertEquals
import org.junit.Test

class TransliterationTest {
  private fun t(s: String) = Transliteration.apply(s)

  @Test fun commonSpellingsBecomeOfficial() {
    assertEquals("Ḥaḍrat Khalīfatul Masīḥ gave the Khuṭbā.", t("Hazrat Khalifatul Masih gave the Khutba."))
    assertEquals("Ḥaḍrat Khalīfatul Masīḥ", t("Hadhrat Khalifa tul Maseeh"))
    assertEquals("Ḥuḍūr said", t("Huzoor said"))
    assertEquals("the Jamā‘at", t("the Jamaat"))
    assertEquals("the Jamā‘at", t("the Jama'at"))
    assertEquals("Jalsa Sālāna in Qādiān", t("Jalsa Salana in Qadian"))
    assertEquals("Ijtimā‘ of Khuddāmul Ahmadiyya", t("Ijtema of Khuddam-ul-Ahmadiyya"))
    assertEquals("Lajna Imāillāh and Anṣārullāh", t("Lajna Imaillah and Ansarullah"))
    assertEquals("Aṭfālul Aḥmadiyya", t("Atfal ul Ahmadiyya"))
    assertEquals("Qur’ān", t("Quran"))
    assertEquals("‘Īd", t("Eid"))
    assertEquals("Bai‘at", t("Baiat"))
    assertEquals("Ḥadīth", t("Hadees"))
  }

  @Test fun izafatAndConnectors() {
    assertEquals("Waqf Nau", t("Waqf-e-Nau"))
    assertEquals("Waqf Nau", t("Waqfe Nau"))
    assertEquals("Majlis Shūrā", t("Majlis-e-Shura"))
    assertEquals("Taḥrīk-i-Jadīd", t("Tehrik-e-Jadid"))
    assertEquals("Taḥrīk-i-Jadīd", t("Tahrik Jadid"))
    assertEquals("Iṣlāḥ-o-Irshād", t("Islah o Irshad"))
    assertEquals("Masīḥ Mau‘ūd", t("Masih-e-Maud"))
  }

  @Test fun longestPhraseWins() {
    assertEquals("Khalīfatul Masīḥil Awwal", t("Khalifatul Masih ul Awwal"))
    assertEquals("Khalīfatul Masīḥir Rābi‘", t("Khalifatul Masihir Rabi"))
    assertEquals("Wakīlut Tabshīr", t("Wakil ul Tabshir"))
    assertEquals("Wakīlut Tabshīr", t("Wakilut Tabshir"))
    assertEquals("Wakīlul Māl III", t("Wakilul Mal III"))
    assertEquals("Majlis Mushāwarat", t("majlis mushawarat"))
  }

  @Test fun punctuationAndPossessivesKept() {
    assertEquals("Ḥuḍūr’s message, Jamā‘at's work.", t("Huzoor’s message, Jamaat's work."))
    // A phrase never spans punctuation: "Waqf. Nau" stays two words.
    assertEquals("Waqf. Nau", t("Waqf. Nau"))
  }

  @Test fun englishWordsUntouched() {
    val s = "I am at the mall with my ID, amen. Allah knows. The mouse ate sales data, Rabbi."
    assertEquals(s, t(s))
    assertEquals("Hello world, how are you today?", t("Hello world, how are you today?"))
    assertEquals("", t(""))
  }

  @Test fun otherScriptsUntouched() {
    val ur = "حضرت خلیفۃ المسیح نے خطبہ دیا"
    assertEquals(ur, t(ur))
  }

  @Test fun realTranscript() {
    assertEquals(
      "Majlis Khuddāmul Ahmadiyya will have to tell Ṣadr ṣāḥib about which Majdis are they going to and how they're going to work with Ṣan‘at-o-Tijārat.",
      t("Majlis Khudna Mul Ahmadiyya will have to tell Sadhar Sahib about which Majdis are they going to and how they're going to work with San'at-o-Tijarat."),
    )
  }

  @Test fun greeting() {
    for (said in listOf("Assalamu alaikum", "Assalam o Alaikum", "As-salamu alaykum", "Asalam alaikum", "Salaam alaikum", "Assalamualaikum"))
      assertEquals(said, "Assalām ‘Alaikum, everyone.", t("$said, everyone."))
  }

  @Test fun reply() {
    for (said in listOf("Walaikum salam", "Wa alaikum salam", "Wa alaikum assalam", "Walaikum assalam", "Wa alaykum as-salam",
      "Walaikumus salam", "Wa'alaikum salaam", "Waalaikumsalam"))
      assertEquals(said, "Wa'laikum Salām, brother.", t("$said, brother."))
  }

  @Test fun thanks() {
    for (said in listOf("Jazakallah", "JazakAllah", "Jazak Allah", "Jazak'Allah", "jazakalla", "Jazaak Allah"))
      assertEquals(said, "Jazāk'Allāh for the help.", t("$said for the help."))
    assertEquals("Jazāk'Allāh Khair", t("Jazakallah Khair"))
  }

  @Test fun reportedMishearings() {
    assertEquals("Jazāk'Allāh, see you at Jalsa Sālāna.", t("Jazakullah, see you at Jaza Solana."))
    assertEquals("Jalsa Sālāna", t("Jalsa Solana"))
    assertEquals("Jalsa Sālāna", t("Jalsa Salana"))
    assertEquals("Our Ḥalqa meets on Friday.", t("Our Halka meets on Friday."))
    assertEquals("Ḥalqa", t("Halqa"))
  }

  @Test fun jadidAndAfsar() {
    assertEquals(
      "Taḥrīk-i-Jadīd and Waqf Jadīd will be there too along with their Afsar Jalsa Gāh.",
      t("Tarik Jade and Wakse Jade will be there too along with their Afsir Jalsa Gāh."),
    )
    assertEquals("Afsar Jalsa Gāh", t("Afsur Jalsa Gah"))
    assertEquals("Afsar", t("Afsar"))
    assertEquals("A jade ring", t("A jade ring"))
  }

  @Test fun qaidSahib() {
    assertEquals("Please ask Qā’id ṣāḥib.", t("Please ask Kait Saib."))
    assertEquals("Qā’id ṣāḥib", t("Qaid Sahib"))
    assertEquals("Qā’id ṣāḥib", t("Kaid Sahab"))
    assertEquals("Ḥiṣṣa Jā’idād", t("Hissa Jaidad"))
  }

  @Test fun qaidSabAndTeharike() {
    assertEquals("Qā’id ṣāḥib", t("Khait Sab"))
    assertEquals("Ṣadr ṣāḥib", t("Sadar Sab"))
    for (said in listOf("Teharike Jade", "Teharik Jade", "Tehrike Jade", "Tehreek Jade", "Teharike Jadid", "Tehreek Jadid"))
      assertEquals(said, "Taḥrīk-i-Jadīd", t(said))
  }

  @Test fun kaiSahib() {
    for (said in listOf("Kai Sahib", "Kai Sahab", "Kai Saib", "Kai Sab", "Qaid Sahib", "Khait Sab"))
      assertEquals(said, "Please ask Qā’id ṣāḥib.", t("Please ask $said."))
    assertEquals("Kai is here.", t("Kai is here."))
  }

  @Test fun amila() {
    for (said in listOf("Amla", "amla", "Aamla", "Amlah", "Amila", "Aamila"))
      assertEquals(said, "The ‘Āmila meeting is today.", t("The $said meeting is today."))
  }

  @Test fun terekiAndMukfejade() {
    assertEquals("Taḥrīk-i-Jadīd and Waqf Jadīd", t("Tereki Jade and Mukfejade"))
    for (said in listOf("Tereki Jade", "Tereke Jade", "Terek Jade", "Tereek Jade", "Tereki Jadid"))
      assertEquals(said, "Taḥrīk-i-Jadīd", t(said))
    for (said in listOf("Mukfejade", "Mukfe Jade", "Wakfejade", "Waqfe Jade", "Waqfe Jadid"))
      assertEquals(said, "Waqf Jadīd", t(said))
  }

  @Test fun sadrSahib() {
    for (said in listOf("Sadasayab", "Sadasab", "sada sab", "Sada Sayab", "Sada Sahib", "Sadar Sahib", "Sadr Sahab"))
      assertEquals(said, "Please tell Ṣadr ṣāḥib.", t("Please tell $said."))
  }

  @Test fun kaitzabAndInshallah() {
    assertEquals("Qā’id ṣāḥib will come inshā’Allāh.", t("Kaitzab will come inshallah."))
    for (said in listOf("Kaitzab", "Kaitsab", "Kait Sab", "Kaid Sab"))
      assertEquals(said, "Qā’id ṣāḥib", t(said))
    for (said in listOf("Inshallah", "InshaAllah", "Insha Allah", "Insha'Allah", "In sha Allah", "Inshaallah", "Inshalla"))
      assertEquals(said, "See you then, inshā’Allāh.", t("See you then, $said."))
    assertEquals("Allah", t("Allah"))
  }

  @Test fun kaitzaAndAlikum() {
    assertEquals("Assalām ‘Alaikum, Qā’id ṣāḥib.", t("Aslam alikum, Kaitza."))
    for (said in listOf("Aslam Alikum", "Aslam Alaikum", "Asalam alikum", "Assalam alikum", "Salam alikum"))
      assertEquals(said, "Assalām ‘Alaikum", t(said))
    for (said in listOf("Walikum salam", "Wa alikum salam", "Walikum assalam"))
      assertEquals(said, "Wa'laikum Salām", t(said))
    assertEquals("Aslam is here.", t("Aslam is here."))
  }

  @Test fun ofSirIsAfsar() {
    assertEquals(
      "Afsar Jalsa Sālāna, Afsar Jalsa Gāh, Afsar Khidmat Khalq.",
      t("Of Sir Jalsa Sālāna, of Sir Jalsa Gāh, of Sir Hidmate Khalk."),
    )
    assertEquals("Afsar Jalsa Sālāna", t("of sir Jalsa Salana"))
    assertEquals("Khidmat Khalq", t("Hidmate Khalk"))
    assertEquals("Khidmat Khalq", t("Hidmat-e-Khalq"))
    assertEquals("The knighthood of Sir John.", t("The knighthood of Sir John."))
  }

  @Test fun muhtamim() {
    for (said in listOf("Motonim", "Motamim", "Mutamim", "Mohtamim", "Muhtamim"))
      assertEquals(said, "Muhtamim ṣāḥib will speak.", t("$said Sahib will speak."))
  }

  @Test fun rabita() {
    for (said in listOf("Rapta", "Rabta", "Rabtah", "Rabita", "Raabta"))
      assertEquals(said, "Please stay in Rābiṭa with him.", t("Please stay in $said with him."))
    assertEquals("Rābi‘", t("Rabi"))
  }

  @Test fun khHeardAsH() {
    assertEquals("Khuddām", t("Huddham"))
    assertEquals("Khuddām", t("huddam"))
    assertEquals("Majlis Khuddāmul Ahmadiyya meets today.", t("Majlis Huddham ul Ahmadiyya meets today."))
    assertEquals("Majlis Khuddāmul Ahmadiyya", t("Majlis Huddhamul Ahmadiyya"))
    assertEquals("Khilāfat", t("Hilafat"))
  }

  @Test fun nearMissPhrasesOnly() {
    assertEquals("Khuddāmul Ahmadiyya", t("Khudna Mul Ahmadiyya"))
    assertEquals("Khalīfatul Masīḥ", t("Khalifatul Masiha"))
    // Single words are never matched loosely, and short phrases need an exact key.
    assertEquals("A Muslim shared the parallel results.", t("A Muslim shared the parallel results."))
    assertEquals("abuse occurs in the area of products", t("abuse occurs in the area of products"))
  }

  @Test fun everyTermMapsToItself() {
    for (term in Transliteration.TERMS + Transliteration.DERIVED_TERMS) assertEquals(term, t(term))
  }
}
